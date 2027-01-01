#include "wilo_bt.h"

#ifdef USE_ESP32

#include "esphome/components/esp32_ble/ble_uuid.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace esphome {
namespace wilo_bt {

static const char *const TAG = "wilo_bt";

static const espbt::ESPBTUUID SERVICE_UUID = espbt::ESPBTUUID::from_raw(wilo_protocol::WILO_SERVICE_UUID);
static const espbt::ESPBTUUID TX_DATA_UUID = espbt::ESPBTUUID::from_raw(wilo_protocol::WILO_TX_DATA_UUID);
static const espbt::ESPBTUUID RX_DATA_UUID = espbt::ESPBTUUID::from_raw(wilo_protocol::WILO_RX_DATA_UUID);
static const espbt::ESPBTUUID RX_CREDITS_UUID = espbt::ESPBTUUID::from_raw(wilo_protocol::WILO_RX_CREDITS_UUID);
static const espbt::ESPBTUUID TX_CREDITS_UUID = espbt::ESPBTUUID::from_raw(wilo_protocol::WILO_TX_CREDITS_UUID);

// Query groups verified against Wilo-Assistant 6.13.0 and live Stratos PICO
static const std::array<uint16_t, 3> METADATA_BATCH_KEYS = {
    wilo_protocol::KEY_DEVICE_NAME, wilo_protocol::KEY_PUMP_TYPE, wilo_protocol::KEY_PUMP_FAMILY,
};

static const std::array<uint16_t, 3> STATIC_SINGLE_KEYS = {
    wilo_protocol::KEY_SOFTWARE_VERSION,
    wilo_protocol::KEY_SERIAL_NUMBER,
    wilo_protocol::KEY_DEVICE_UUID,
};

// Polled periodically (0x06F5..0x06F7 return nested CBOR maps; 0x0C8B/0x060F/0x060A single GETs)
static const std::array<uint16_t, 6> CONFIG_SINGLE_KEYS = {
    wilo_protocol::KEY_SETPOINT_MIN_MAP,
    wilo_protocol::KEY_SETPOINT_MAX_MAP,
    wilo_protocol::KEY_SETPOINT_SCALE_MAP,
    wilo_protocol::KEY_ACTIVE_ALARMS,
    wilo_protocol::KEY_AIR_VENTING_STATUS,
    wilo_protocol::KEY_AIR_VENTING_REMAINING,
};

static const std::array<uint16_t, 9> LIVE_BATCH_KEYS = {
    wilo_protocol::KEY_MAX_HEAD,          wilo_protocol::KEY_MAX_FLOW,     wilo_protocol::KEY_OPERATING_SECONDS,
    wilo_protocol::KEY_ACTUAL_HEAD,       wilo_protocol::KEY_ACTUAL_FLOW,  wilo_protocol::KEY_MOTOR_SPEED,
    wilo_protocol::KEY_MEDIUM_TEMP,       wilo_protocol::KEY_ELECTRICAL_POWER, wilo_protocol::KEY_ELECTRICAL_ENERGY,
};

static const std::array<uint16_t, 4> STATUS_BATCH_KEYS = {
    wilo_protocol::KEY_APPLICATION_TYPE,
    wilo_protocol::KEY_SUB_APPLICATION_TYPE,
    wilo_protocol::KEY_INSTALLATION_TYPE,
    wilo_protocol::KEY_PUMP_OPERATION_MODE,
};

static const std::array<uint16_t, 4> LIVE_SINGLE_KEYS = {
    wilo_protocol::KEY_NIGHT_SETBACK,
    wilo_protocol::KEY_PRESSURE_INDEPENDENT_VALVE,
    wilo_protocol::KEY_CONTROL_MODE,
    wilo_protocol::KEY_SETPOINT_NORM,
};

static constexpr uint32_t ENCRYPTION_WAIT_TIMEOUT_MS = 2500;
static constexpr uint32_t FLOW_INIT_TIMEOUT_MS = 2000;
static constexpr uint32_t BOOTSTRAP_TIMEOUT_MS = 2000;
static constexpr uint32_t AUTH_TIMEOUT_MS = 10000;
static constexpr uint32_t REQUEST_STALE_TIMEOUT_MS = 15000;
// How long an unanswered request holds back the next one
static constexpr uint32_t REQUEST_IN_FLIGHT_TIMEOUT_MS = 5000;
// Return exactly as many RX credits as the pump has used, in blocks of this size
static constexpr uint8_t RX_CREDIT_REFILL = 12;
// Expired requests in a row, without any data, before the pump gets extra RX credits
static constexpr uint8_t SILENT_REQUESTS_BEFORE_REFILL = 3;
static constexpr uint32_t RX_CREDIT_RETRY_DELAY_MS = 1000;
static constexpr size_t MAX_OUTGOING_QUEUE_SIZE = 48;

// Auth entity callbacks
void WiloSessionPinNumber::control(float value) {
  const auto pin = static_cast<uint16_t>(std::lround(std::clamp(value, 0.0f, 9999.0f)));
  this->publish_state(pin);
  this->parent_->set_session_pin(pin);
}

void WiloAuthenticateButton::press_action() { this->parent_->trigger_authentication(); }

void WiloRequestPinButton::press_action() { this->parent_->trigger_request_pin(); }

// Pump control entity callbacks
void WiloPumpRunSwitch::write_state(bool state) { this->parent_->command_pump_run(state); }

void WiloNightSetbackSwitch::write_state(bool state) { this->parent_->command_night_setback(state); }

void WiloPressureIndependentValveSwitch::write_state(bool state) {
  this->parent_->command_pressure_independent_valve(state);
}

void WiloAirVentingSwitch::write_state(bool state) { this->parent_->command_air_venting(state); }

void WiloSetpointNumber::control(float value) { this->parent_->command_setpoint_meters(value); }

void WiloSetpointPercentNumber::control(float value) { this->parent_->command_setpoint_percent(value); }

void WiloControlModeSelect::control(const std::string &value) { this->parent_->command_control_mode(value); }

void WiloManualRestartButton::press_action() { this->parent_->command_manual_restart(); }

void WiloResetEnergyButton::press_action() { this->parent_->command_reset_energy(); }

const char *WiloBtComponent::state_to_string_(ProtocolState state) {
  switch (state) {
    case ProtocolState::DISCONNECTED:
      return "Disconnected";
    case ProtocolState::CONNECTING:
      return "Connecting";
    case ProtocolState::WAIT_ENCRYPTION:
      return "Encrypting";
    case ProtocolState::SUBSCRIBING_NOTIFY:
    case ProtocolState::SUBSCRIBING_INDICATE:
      return "Subscribing";
    case ProtocolState::FLOW_INIT:
      return "Flow Control Init";
    case ProtocolState::BOOTSTRAP:
      return "Bootstrap";
    case ProtocolState::WAIT_PIN:
      return "Waiting for PIN";
    case ProtocolState::AUTHENTICATING:
      return "Authenticating";
    case ProtocolState::READY:
      return "Ready";
  }
  return "Unknown";
}

void WiloBtComponent::setup() {
  this->reset_session_state_();
  if (this->session_pin_number_ != nullptr) {
    this->session_pin_number_->publish_state(this->session_pin_);
  }
  this->publish_status_entities_();
}

void WiloBtComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "Wilo Smart Connect BT:");
  ESP_LOGCONFIG(TAG, "  Update Interval: %u ms", this->update_interval_ms_);
  ESP_LOGCONFIG(TAG, "  Config Poll Interval: %u ms", this->config_poll_interval_ms_);
  ESP_LOGCONFIG(TAG, "  Debug Protocol: %s", YESNO(this->debug_protocol_));
  LOG_NUMBER("  ", "Session PIN", this->session_pin_number_);
  LOG_BUTTON("  ", "Authenticate", this->authenticate_button_);
  LOG_BUTTON("  ", "Request PIN", this->request_pin_button_);
  LOG_SWITCH("  ", "Pump Run", this->pump_run_switch_);
  LOG_SWITCH("  ", "Night Setback", this->night_setback_switch_);
  LOG_SWITCH("  ", "Pressure Independent Valve", this->pressure_independent_valve_switch_);
  LOG_SWITCH("  ", "Air Venting", this->air_venting_switch_);
  LOG_NUMBER("  ", "Setpoint Control", this->setpoint_control_number_);
  LOG_NUMBER("  ", "Setpoint Percent Control", this->setpoint_percent_control_number_);
  LOG_SELECT("  ", "Control Mode Select", this->control_mode_select_);
  LOG_BUTTON("  ", "Manual Restart", this->manual_restart_button_);
  LOG_BUTTON("  ", "Reset Energy", this->reset_energy_button_);
  LOG_BINARY_SENSOR("  ", "Connected", this->connected_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Authenticated", this->authenticated_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Waiting For PIN", this->waiting_for_pin_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Active Fault", this->active_fault_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Active Warning", this->active_warning_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Air Venting Active", this->air_venting_active_binary_sensor_);
  LOG_SENSOR("  ", "Flow Rate", this->flow_rate_sensor_);
  LOG_SENSOR("  ", "Differential Pressure", this->differential_pressure_sensor_);
  LOG_SENSOR("  ", "Medium Temperature", this->medium_temperature_sensor_);
  LOG_SENSOR("  ", "Power", this->power_sensor_);
  LOG_SENSOR("  ", "Energy", this->energy_sensor_);
  LOG_SENSOR("  ", "Speed", this->speed_sensor_);
  LOG_SENSOR("  ", "Operating Hours", this->operating_hours_sensor_);
  LOG_SENSOR("  ", "Setpoint", this->setpoint_sensor_);
  LOG_SENSOR("  ", "Setpoint Percent", this->setpoint_percent_sensor_);
  LOG_SENSOR("  ", "Max Head", this->max_head_sensor_);
  LOG_SENSOR("  ", "Max Flow", this->max_flow_sensor_);
  LOG_SENSOR("  ", "Air Venting Remaining", this->air_venting_remaining_sensor_);
  LOG_SENSOR("  ", "Pump Status Code", this->pump_status_code_sensor_);
  LOG_SENSOR("  ", "Control Mode Code", this->control_mode_code_sensor_);
  LOG_TEXT_SENSOR("  ", "Device Name", this->device_name_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Pump Type", this->pump_type_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Serial Number", this->serial_number_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Software Version", this->software_version_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Control Mode", this->control_mode_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Active Alarms", this->active_alarms_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Protocol State", this->protocol_state_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Raw Static JSON", this->raw_static_json_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Raw Live JSON", this->raw_live_json_text_sensor_);
}

void WiloBtComponent::loop() {
  const uint32_t now = millis();

  this->receiver_.expire(now);

  switch (this->protocol_state_) {
    case ProtocolState::WAIT_ENCRYPTION:
      if (this->encryption_ready_ || this->state_timer_.expired(now)) {
        if (!this->encryption_ready_) {
          ESP_LOGD(TAG, "Proceeding to GATT subscriptions after encryption wait timeout.");
        }
        this->start_subscriptions_();
      }
      break;
    case ProtocolState::FLOW_INIT:
      if (this->got_initial_tx_credits_ &&
          this->initial_credit_writes_completed_ >= wilo_protocol::WILO_INITIAL_RX_CREDIT_WRITES &&
          !this->rx_credit_in_flight_) {
        this->start_bootstrap_();
      } else if (this->state_timer_.expired(now)) {
        if (!this->got_initial_tx_credits_) {
          ESP_LOGW(TAG, "No initial TX credit indication received; seeding %u fallback credits.",
                   wilo_protocol::WILO_FALLBACK_TX_CREDITS);
          this->tx_credits_ = wilo_protocol::WILO_FALLBACK_TX_CREDITS;
          this->got_initial_tx_credits_ = true;
        }
        this->start_bootstrap_();
      }
      break;
    case ProtocolState::BOOTSTRAP:
      if (this->state_timer_.expired(now)) {
        ESP_LOGI(TAG, "Bootstrap complete (client_addr=0x%02X, max_frame=%u). Waiting for session PIN.",
                 this->client_addr_, this->max_frame_size_);
        this->state_timer_.clear();
        this->set_protocol_state_(ProtocolState::WAIT_PIN);
      }
      break;
    case ProtocolState::AUTHENTICATING:
      if (this->state_timer_.expired(now)) {
        ESP_LOGW(TAG, "Session PIN authentication timed out. Check the PIN on the pump display and retry.");
        this->state_timer_.clear();
        this->set_protocol_state_(ProtocolState::WAIT_PIN);
      }
      break;
    default:
      break;
  }

  this->process_rx_credit_queue_();
  this->expire_measurements_(now);
  this->maybe_schedule_polls_();
  this->process_outgoing_queue_();
  this->expire_stale_requests_();
}

void WiloBtComponent::gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                          esp_ble_gattc_cb_param_t *param) {
  auto *client = this->parent();
  if (client == nullptr) {
    return;
  }

  switch (event) {
    case ESP_GATTC_CONNECT_EVT: {
      if (!client->check_addr(param->connect.remote_bda)) {
        return;
      }
      this->reset_session_state_();
      this->set_protocol_state_(ProtocolState::CONNECTING);
      this->encryption_ready_ = client->is_paired();
      if (!this->encryption_ready_) {
        const esp_err_t err = client->pair();
        if (err != ESP_OK) {
          ESP_LOGW(TAG, "[%s] BLE link encryption request failed (%d).", client->address_str(), err);
        }
      }
      break;
    }
    case ESP_GATTC_OPEN_EVT: {
      if (!client->check_addr(param->open.remote_bda)) {
        return;
      }
      if (param->open.status != ESP_GATT_OK && param->open.status != ESP_GATT_ALREADY_OPEN) {
        ESP_LOGW(TAG, "[%s] Connection open failed (status=%d).", client->address_str(), param->open.status);
        this->reset_session_state_();
      }
      break;
    }
    case ESP_GATTC_SEARCH_CMPL_EVT: {
      if (client->get_conn_id() != param->search_cmpl.conn_id) {
        return;
      }
      // Hold GATT cache until both CCCD writes finish
      this->node_state = espbt::ClientState::CONNECTED;
      if (!this->discover_characteristics_()) {
        ESP_LOGE(TAG, "[%s] Required Wilo GATT characteristics (%s) not found.", client->address_str(),
                 wilo_protocol::WILO_SERVICE_UUID);
        this->node_state = espbt::ClientState::ESTABLISHED;
        client->disconnect();
        return;
      }
      this->services_discovered_ = true;
      if (this->encryption_ready_ || client->is_paired()) {
        this->encryption_ready_ = true;
        this->start_subscriptions_();
      } else {
        this->set_protocol_state_(ProtocolState::WAIT_ENCRYPTION);
        this->state_timer_.arm(millis(), ENCRYPTION_WAIT_TIMEOUT_MS);
      }
      break;
    }
    case ESP_GATTC_WRITE_DESCR_EVT: {
      if (client->get_conn_id() != param->write.conn_id) {
        return;
      }
      if (param->write.status != ESP_GATT_OK) {
        ESP_LOGW(TAG, "[%s] CCCD write failed for handle 0x%04X (status=0x%02X).", client->address_str(),
                 param->write.handle, param->write.status);
        if ((param->write.status == ESP_GATT_INSUF_AUTHENTICATION ||
             param->write.status == ESP_GATT_INSUF_ENCRYPTION) &&
            !this->encryption_ready_) {
          client->pair();
          this->set_protocol_state_(ProtocolState::WAIT_ENCRYPTION);
          this->state_timer_.arm(millis(), ENCRYPTION_WAIT_TIMEOUT_MS);
        }
        return;
      }
      if (param->write.handle == this->rx_data_cccd_handle_ &&
          this->protocol_state_ == ProtocolState::SUBSCRIBING_NOTIFY) {
        this->set_protocol_state_(ProtocolState::SUBSCRIBING_INDICATE);
        const esp_err_t err = client->register_for_notify(this->rx_credits_handle_);
        if (err != ESP_OK) {
          ESP_LOGE(TAG, "[%s] Failed to register for credit indications (%d).", client->address_str(), err);
          this->node_state = espbt::ClientState::ESTABLISHED;
          client->disconnect();
        }
      } else if (param->write.handle == this->rx_credits_cccd_handle_ &&
                 this->protocol_state_ == ProtocolState::SUBSCRIBING_INDICATE) {
        // Both CCCDs are written; safe for BLEClient to release GATT cache now
        this->node_state = espbt::ClientState::ESTABLISHED;
        this->begin_flow_init_();
      }
      break;
    }
    case ESP_GATTC_NOTIFY_EVT: {
      if (client->get_conn_id() != param->notify.conn_id) {
        return;
      }
      if (param->notify.handle == this->rx_data_handle_) {
        this->handle_notify_chunk_(param->notify.value, param->notify.value_len);
        this->expired_without_data_ = 0;
        // Granting more than was used lets the pump's credit balance grow without limit.
        if (++this->rx_chunks_since_grant_ >= RX_CREDIT_REFILL) {
          this->rx_chunks_since_grant_ = 0;
          this->queue_rx_credit_grant_(1);
        }
      } else if (param->notify.handle == this->rx_credits_handle_) {
        this->handle_indicate_(param->notify.value, param->notify.value_len);
      }
      break;
    }
    case ESP_GATTC_WRITE_CHAR_EVT: {
      if (client->get_conn_id() != param->write.conn_id) {
        return;
      }
      if (param->write.handle == this->tx_credits_handle_) {
        this->rx_credit_in_flight_ = false;
        if (param->write.status != ESP_GATT_OK) {
          ESP_LOGW(TAG, "[%s] RX credit write failed (status=0x%02X). Retrying.", client->address_str(),
                   param->write.status);
          this->rx_credit_retry_timer_.arm(millis(), RX_CREDIT_RETRY_DELAY_MS);
          this->queue_rx_credit_grant_(1);
        } else if (this->protocol_state_ == ProtocolState::FLOW_INIT) {
          this->initial_credit_writes_completed_++;
          if (this->got_initial_tx_credits_ &&
              this->initial_credit_writes_completed_ < wilo_protocol::WILO_INITIAL_RX_CREDIT_WRITES) {
            this->queue_rx_credit_grant_(1);
          }
        }
        this->process_rx_credit_queue_();
      }
      break;
    }
    case ESP_GATTC_DISCONNECT_EVT: {
      if (!client->check_addr(param->disconnect.remote_bda)) {
        return;
      }
      ESP_LOGI(TAG, "[%s] Disconnected (reason=0x%02X).", client->address_str(), param->disconnect.reason);
      this->reset_session_state_();
      break;
    }
    case ESP_GATTC_CLOSE_EVT: {
      if (client->get_conn_id() != param->close.conn_id) {
        return;
      }
      this->reset_session_state_();
      break;
    }
    default:
      break;
  }
}

void WiloBtComponent::gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
  auto *client = this->parent();
  if (client == nullptr) {
    return;
  }
  if (event == ESP_GAP_BLE_AUTH_CMPL_EVT && client->check_addr(param->ble_security.auth_cmpl.bd_addr)) {
    if (param->ble_security.auth_cmpl.success) {
      this->encryption_ready_ = true;
      ESP_LOGI(TAG, "[%s] BLE link encryption established.", client->address_str());
      if (this->services_discovered_ && this->protocol_state_ == ProtocolState::WAIT_ENCRYPTION) {
        this->start_subscriptions_();
      }
    } else {
      ESP_LOGW(TAG, "[%s] BLE link encryption failed (reason=0x%02X).", client->address_str(),
               param->ble_security.auth_cmpl.fail_reason);
    }
  }
}

void WiloBtComponent::set_session_pin(uint16_t pin) { this->session_pin_ = pin; }

void WiloBtComponent::trigger_authentication() {
  if (this->protocol_state_ == ProtocolState::DISCONNECTED) {
    ESP_LOGW(TAG, "Cannot authenticate while disconnected.");
    return;
  }
  if (this->protocol_state_ == ProtocolState::READY) {
    ESP_LOGI(TAG, "Already authenticated.");
    return;
  }
  if (this->protocol_state_ == ProtocolState::AUTHENTICATING) {
    ESP_LOGI(TAG, "Authentication already in flight.");
    return;
  }
  this->auth_requested_ = true;
  if (this->protocol_state_ == ProtocolState::WAIT_PIN) {
    this->queue_authentication_frame_();
  } else {
    ESP_LOGI(TAG, "Authentication queued; waiting for bootstrap to finish.");
  }
}

void WiloBtComponent::trigger_request_pin() {
  if (this->protocol_state_ == ProtocolState::DISCONNECTED || this->tx_data_handle_ == 0) {
    ESP_LOGW(TAG, "Cannot request PIN while disconnected.");
    return;
  }
  ESP_LOGI(TAG, "Re-sending session PIN request to pump display.");
  this->queue_envelope_frame_(wilo_protocol::build_pin_request_frame(), 50, true, false);
}

void WiloBtComponent::command_pump_run(bool run) {
  if (this->protocol_state_ != ProtocolState::READY) {
    ESP_LOGW(TAG, "Ignoring pump_run=%s: session not ready.", ONOFF(run));
    this->publish_decoded_sensors_();
    return;
  }
  ESP_LOGI(TAG, "Command: Pump Run -> %s (0x0669=%u)", ONOFF(run), run ? 1 : 0);
  this->queue_raw_write(wilo_protocol::KEY_PUMP_OPERATION_MODE, wilo_protocol::encode_cbor_uint(run ? 1 : 0));
}

void WiloBtComponent::command_night_setback(bool enabled) {
  if (this->protocol_state_ != ProtocolState::READY) {
    ESP_LOGW(TAG, "Ignoring night_setback=%s: session not ready.", ONOFF(enabled));
    this->publish_decoded_sensors_();
    return;
  }
  ESP_LOGI(TAG, "Command: Night Setback -> %s (0x025A=%u)", ONOFF(enabled), enabled ? 1 : 0);
  this->queue_raw_write(wilo_protocol::KEY_NIGHT_SETBACK, wilo_protocol::encode_cbor_uint(enabled ? 1 : 0));
}

void WiloBtComponent::command_pressure_independent_valve(bool enabled) {
  if (this->protocol_state_ != ProtocolState::READY) {
    ESP_LOGW(TAG, "Ignoring pressure_independent_valve=%s: session not ready.", ONOFF(enabled));
    this->publish_decoded_sensors_();
    return;
  }
  ESP_LOGI(TAG, "Command: Pressure Independent Valve -> %s (0x0191=%u)", ONOFF(enabled), enabled ? 1 : 0);
  this->queue_raw_write(wilo_protocol::KEY_PRESSURE_INDEPENDENT_VALVE,
                        wilo_protocol::encode_cbor_uint(enabled ? 1 : 0));
}

void WiloBtComponent::command_air_venting(bool start) {
  if (this->protocol_state_ != ProtocolState::READY) {
    ESP_LOGW(TAG, "Ignoring air_venting=%s: session not ready.", ONOFF(start));
    this->publish_decoded_sensors_();
    return;
  }
  ESP_LOGI(TAG, "Command: Air Venting -> %s (0x0605=%u)", start ? "START" : "STOP", start ? 1 : 0);
  this->queue_raw_write(wilo_protocol::KEY_AIR_VENTING, wilo_protocol::encode_cbor_uint(start ? 1 : 0));
}

void WiloBtComponent::command_setpoint_meters(float meters) {
  if (this->protocol_state_ != ProtocolState::READY || this->mode_change_.locked()) {
    ESP_LOGW(TAG, "Ignoring setpoint=%.2f m: waiting for a confirmed control mode.", meters);
    this->publish_decoded_sensors_();
    return;
  }
  const auto *mode_val = this->find_cached_value_(wilo_protocol::KEY_CONTROL_MODE);
  const auto *scale_map = this->find_cached_value_(wilo_protocol::KEY_SETPOINT_SCALE_MAP);
  const auto *min_map = this->find_cached_value_(wilo_protocol::KEY_SETPOINT_MIN_MAP);
  const auto *max_map = this->find_cached_value_(wilo_protocol::KEY_SETPOINT_MAX_MAP);

  if (mode_val == nullptr || mode_val->type != wilo_protocol::CborValue::Type::UNSIGNED || scale_map == nullptr) {
    ESP_LOGW(TAG, "Cannot write setpoint in meters yet: control mode or scale map (0x06F7) not loaded.");
    return;
  }
  const uint64_t mode = mode_val->unsigned_value;
  if (!wilo_protocol::is_pressure_mode(mode)) {
    ESP_LOGW(TAG, "Setpoint in meters is only valid in dp-c/dp-v modes (current mode=%llu). Use setpoint_percent_control.",
             static_cast<unsigned long long>(mode));
    this->publish_decoded_sensors_();
    return;
  }

  uint16_t raw_q14 = 0;
  if (!wilo_protocol::encode_physical_setpoint(meters, mode, *scale_map, min_map, max_map, &raw_q14)) {
    ESP_LOGW(TAG, "Failed to encode setpoint=%.2f m for mode=%llu.", meters, static_cast<unsigned long long>(mode));
    this->publish_decoded_sensors_();
    return;
  }

  ESP_LOGI(TAG, "Command: Setpoint -> %.2f m (mode=%llu, 0x0079=%u)", meters, static_cast<unsigned long long>(mode),
           raw_q14);
  this->queue_raw_write(wilo_protocol::KEY_SETPOINT_NORM, wilo_protocol::encode_cbor_uint(raw_q14));
}

void WiloBtComponent::command_setpoint_percent(float percent) {
  if (this->protocol_state_ != ProtocolState::READY || this->mode_change_.locked()) {
    ESP_LOGW(TAG, "Ignoring setpoint=%.1f%%: waiting for a confirmed control mode.", percent);
    return;
  }
  const auto *mode = this->find_cached_value_(wilo_protocol::KEY_CONTROL_MODE);
  const auto *min_map = this->find_cached_value_(wilo_protocol::KEY_SETPOINT_MIN_MAP);
  const auto *max_map = this->find_cached_value_(wilo_protocol::KEY_SETPOINT_MAX_MAP);
  uint16_t raw_q14 = 0;
  if (mode == nullptr || mode->type != wilo_protocol::CborValue::Type::UNSIGNED ||
      !wilo_protocol::encode_percent_setpoint(percent, mode->unsigned_value, min_map, max_map, &raw_q14)) {
    ESP_LOGW(TAG, "No manual setpoint or missing limits for the current mode, ignoring %.1f%%.", percent);
    return;
  }
  ESP_LOGI(TAG, "Command: Setpoint Percent -> %.1f%% (0x0079=%u)", percent, raw_q14);
  this->queue_raw_write(wilo_protocol::KEY_SETPOINT_NORM, wilo_protocol::encode_cbor_uint(raw_q14));
}

void WiloBtComponent::command_control_mode(const std::string &mode_name) {
  if (this->protocol_state_ != ProtocolState::READY) {
    ESP_LOGW(TAG, "Ignoring control_mode='%s': session not ready.", mode_name.c_str());
    this->publish_decoded_sensors_();
    return;
  }
  uint16_t mode_id = 0;
  if (!wilo_protocol::control_mode_from_string(mode_name, &mode_id)) {
    ESP_LOGW(TAG, "Unsupported control mode option '%s'.", mode_name.c_str());
    this->publish_decoded_sensors_();
    return;
  }
  ESP_LOGI(TAG, "Command: Control Mode -> '%s' (0x0001=%u)", mode_name.c_str(), mode_id);
  this->queue_raw_write(wilo_protocol::KEY_CONTROL_MODE, wilo_protocol::encode_cbor_uint(mode_id));
}

void WiloBtComponent::command_manual_restart() {
  if (this->protocol_state_ != ProtocolState::READY) {
    ESP_LOGW(TAG, "Ignoring manual_restart: session not ready.");
    return;
  }
  ESP_LOGI(TAG, "Command: Manual Restart (0x05C9=1)");
  this->queue_raw_write(wilo_protocol::KEY_MANUAL_RESTART, wilo_protocol::encode_cbor_uint(1));
}

void WiloBtComponent::command_reset_energy() {
  if (this->protocol_state_ != ProtocolState::READY) {
    ESP_LOGW(TAG, "Ignoring reset_energy: session not ready.");
    return;
  }
  ESP_LOGI(TAG, "Command: Reset Energy Meter (0x0A22=0)");
  this->queue_raw_write(wilo_protocol::KEY_RESET_ENERGY, wilo_protocol::encode_cbor_uint(0));
}

void WiloBtComponent::queue_raw_write(uint16_t key, const std::vector<uint8_t> &cbor_payload, uint8_t coap_code) {
  if (this->protocol_state_ != ProtocolState::READY) {
    ESP_LOGW(TAG, "Ignoring write to 0x%04X: session not ready.", key);
    return;
  }
  OutgoingFrame frame;
  if (key == wilo_protocol::KEY_SETPOINT_NORM) {
    const auto *mode = this->find_cached_value_(wilo_protocol::KEY_CONTROL_MODE);
    wilo_protocol::CborValue raw;
    if (mode == nullptr || mode->type != wilo_protocol::CborValue::Type::UNSIGNED ||
        !wilo_protocol::has_manual_setpoint(mode->unsigned_value) ||
        !wilo_protocol::decode_cbor(cbor_payload.data(), cbor_payload.size(), &raw) ||
        raw.type != wilo_protocol::CborValue::Type::UNSIGNED || raw.unsigned_value > 16384) {
      ESP_LOGW(TAG, "Ignoring invalid setpoint or unconfirmed control mode.");
      return;
    }
    frame.setpoint = {static_cast<uint16_t>(mode->unsigned_value), static_cast<uint16_t>(raw.unsigned_value)};
    ++this->setpoint_writes_;
    this->publish_decoded_sensors_();
  }
  if (key == wilo_protocol::KEY_CONTROL_MODE) {
    wilo_protocol::CborValue target;
    if (!wilo_protocol::decode_cbor(cbor_payload.data(), cbor_payload.size(), &target) ||
        target.type != wilo_protocol::CborValue::Type::UNSIGNED || target.unsigned_value > 255) {
      ESP_LOGW(TAG, "Ignoring invalid control mode.");
      return;
    }
    this->mode_change_.begin(static_cast<int>(target.unsigned_value));
    this->publish_decoded_sensors_();
  }
  frame.message_id = this->next_message_id_++;
  frame.query_keys = {key};
  frame.bucket = RequestBucket::STATIC_DATA;
  frame.kind = RequestKind::WRITE;
  frame.track_response = true;
  frame.min_delay_ms = 150;
  frame.payload = wilo_protocol::build_write_frame(frame.message_id, key, cbor_payload, this->client_addr_, coap_code);
  frame.priority = wilo_protocol::Priority::WRITE;
  wilo_protocol::enqueue(this->outgoing_frames_, std::move(frame));
}

void WiloBtComponent::queue_write_readback_(uint16_t key) {
  switch (key) {
    case wilo_protocol::KEY_CONTROL_MODE:
      this->queue_query_({wilo_protocol::KEY_CONTROL_MODE}, RequestBucket::LIVE_DATA, true);
      this->queue_query_({wilo_protocol::KEY_SETPOINT_NORM}, RequestBucket::LIVE_DATA, true);
      this->queue_query_({wilo_protocol::KEY_SETPOINT_MIN_MAP}, RequestBucket::STATIC_DATA, true);
      this->queue_query_({wilo_protocol::KEY_SETPOINT_MAX_MAP}, RequestBucket::STATIC_DATA, true);
      this->queue_query_({wilo_protocol::KEY_SETPOINT_SCALE_MAP}, RequestBucket::STATIC_DATA, true);
      break;
    case wilo_protocol::KEY_AIR_VENTING:
      this->queue_query_({wilo_protocol::KEY_AIR_VENTING_STATUS}, RequestBucket::STATIC_DATA, true);
      this->queue_query_({wilo_protocol::KEY_AIR_VENTING_REMAINING}, RequestBucket::STATIC_DATA, true);
      break;
    case wilo_protocol::KEY_MANUAL_RESTART:
      this->queue_query_({wilo_protocol::KEY_MANUAL_RESTART_STATUS}, RequestBucket::STATIC_DATA, true);
      break;
    case wilo_protocol::KEY_RESET_ENERGY:
      this->queue_query_({wilo_protocol::KEY_ELECTRICAL_ENERGY}, RequestBucket::LIVE_DATA, true);
      break;
    default:
      this->queue_query_({key}, RequestBucket::LIVE_DATA, true);
      break;
  }
}

void WiloBtComponent::reset_mode_inputs_() {
  // Fence out every read sent before the most recent acknowledgement.
  const uint32_t fence = ++this->request_sequence_;
  this->live_values_.invalidate(wilo_protocol::KEY_CONTROL_MODE, fence);
  this->live_values_.invalidate(wilo_protocol::KEY_SETPOINT_NORM, fence);
  this->static_values_.invalidate(wilo_protocol::KEY_SETPOINT_MIN_MAP, fence);
  this->static_values_.invalidate(wilo_protocol::KEY_SETPOINT_MAX_MAP, fence);
  this->static_values_.invalidate(wilo_protocol::KEY_SETPOINT_SCALE_MAP, fence);
  this->publish_decoded_sensors_();
}

void WiloBtComponent::finish_write_(uint16_t key, bool acknowledged) {
  if (key == wilo_protocol::KEY_CONTROL_MODE) {
    if (!this->mode_change_.finish(acknowledged, millis(), REQUEST_STALE_TIMEOUT_MS)) return;
    this->reset_mode_inputs_();
  }
  if (key == wilo_protocol::KEY_SETPOINT_NORM && this->setpoint_writes_ > 0) {
    if (--this->setpoint_writes_ != 0) return;
    this->live_values_.invalidate(key, ++this->request_sequence_);
    this->publish_decoded_sensors_();
  }
  // A timeout leaves the pump state uncertain. Query it, never replay a write.
  this->queue_write_readback_(key);
}

void WiloBtComponent::reset_session_state_() {
  this->protocol_state_ = ProtocolState::DISCONNECTED;
  this->tx_data_handle_ = 0;
  this->rx_data_handle_ = 0;
  this->rx_credits_handle_ = 0;
  this->tx_credits_handle_ = 0;
  this->rx_data_cccd_handle_ = 0;
  this->rx_credits_cccd_handle_ = 0;
  this->next_message_id_ = 1;
  this->max_frame_size_ = 180;
  this->client_addr_ = 0x13;
  this->tx_credits_ = 0;
  this->initial_credit_writes_completed_ = 0;
  this->pending_rx_credit_writes_ = 0;
  this->rx_credit_in_flight_ = false;
  this->rx_chunks_since_grant_ = 0;
  this->expired_without_data_ = 0;
  this->rx_credit_retry_timer_.clear();
  this->got_initial_tx_credits_ = false;
  this->encryption_ready_ = false;
  this->services_discovered_ = false;
  this->auth_requested_ = false;
  this->auto_auth_attempted_ = false;
  this->static_poll_done_ = false;
  this->air_venting_active_ = false;
  this->state_timer_.clear();
  this->tx_timer_.clear();
  this->live_timer_.clear();
  this->config_timer_.clear();
  this->expiry_timer_.clear();
  this->receiver_.clear();
  this->outgoing_frames_.clear();
  this->pending_requests_.clear();
  this->request_sequence_ = 0;
  this->setpoint_writes_ = 0;
  this->mode_change_ = {};
  this->static_values_.clear();
  this->live_values_.clear();
  this->active_failure_ids_.clear();
  this->failure_details_.clear();
  this->publish_status_entities_();
  this->publish_decoded_sensors_();
  this->publish_alarm_entities_();
  this->publish_raw_json_();
}

void WiloBtComponent::set_protocol_state_(ProtocolState state) {
  if (this->protocol_state_ == state) {
    return;
  }
  this->protocol_state_ = state;
  ESP_LOGD(TAG, "Protocol state -> %s", state_to_string_(state));
  this->publish_status_entities_();
}

void WiloBtComponent::publish_status_entities_() {
  const bool is_connected = this->protocol_state_ != ProtocolState::DISCONNECTED;
  const bool is_authenticated = this->protocol_state_ == ProtocolState::READY;
  const bool is_waiting_pin = this->protocol_state_ == ProtocolState::WAIT_PIN;

  if (this->connected_binary_sensor_ != nullptr) {
    this->connected_binary_sensor_->publish_state(is_connected);
  }
  if (this->authenticated_binary_sensor_ != nullptr) {
    this->authenticated_binary_sensor_->publish_state(is_authenticated);
  }
  if (this->waiting_for_pin_binary_sensor_ != nullptr) {
    this->waiting_for_pin_binary_sensor_->publish_state(is_waiting_pin);
  }
  if (this->protocol_state_text_sensor_ != nullptr) {
    this->protocol_state_text_sensor_->publish_state(state_to_string_(this->protocol_state_));
  }
}

bool WiloBtComponent::discover_characteristics_() {
  auto *client = this->parent();
  auto *tx_data = client->get_characteristic(SERVICE_UUID, TX_DATA_UUID);
  auto *rx_data = client->get_characteristic(SERVICE_UUID, RX_DATA_UUID);
  auto *rx_credits = client->get_characteristic(SERVICE_UUID, RX_CREDITS_UUID);
  auto *tx_credits = client->get_characteristic(SERVICE_UUID, TX_CREDITS_UUID);
  if (tx_data == nullptr || rx_data == nullptr || rx_credits == nullptr || tx_credits == nullptr) {
    return false;
  }

  auto *rx_data_cccd = client->get_config_descriptor(rx_data->handle);
  auto *rx_credits_cccd = client->get_config_descriptor(rx_credits->handle);
  if (rx_data_cccd == nullptr || rx_credits_cccd == nullptr) {
    return false;
  }

  this->tx_data_handle_ = tx_data->handle;
  this->rx_data_handle_ = rx_data->handle;
  this->rx_credits_handle_ = rx_credits->handle;
  this->tx_credits_handle_ = tx_credits->handle;
  this->rx_data_cccd_handle_ = rx_data_cccd->handle;
  this->rx_credits_cccd_handle_ = rx_credits_cccd->handle;

  ESP_LOGD(TAG, "Discovered Wilo handles: tx=0x%04X rx=0x%04X(cccd=0x%04X) ind=0x%04X(cccd=0x%04X) cred=0x%04X",
           this->tx_data_handle_, this->rx_data_handle_, this->rx_data_cccd_handle_, this->rx_credits_handle_,
           this->rx_credits_cccd_handle_, this->tx_credits_handle_);
  return true;
}

void WiloBtComponent::start_subscriptions_() {
  this->state_timer_.clear();
  this->set_protocol_state_(ProtocolState::SUBSCRIBING_NOTIFY);
  const esp_err_t err = this->parent()->register_for_notify(this->rx_data_handle_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to register for data notifications (%d).", err);
    this->node_state = espbt::ClientState::ESTABLISHED;
    this->parent()->disconnect();
  }
}

void WiloBtComponent::begin_flow_init_() {
  this->set_protocol_state_(ProtocolState::FLOW_INIT);
  this->initial_credit_writes_completed_ = 0;
  this->got_initial_tx_credits_ = false;
  this->tx_credits_ = 0;
  this->state_timer_.arm(millis(), FLOW_INIT_TIMEOUT_MS);
  this->queue_rx_credit_grant_(1);
  this->process_rx_credit_queue_();
}

void WiloBtComponent::start_bootstrap_() {
  this->outgoing_frames_.clear();
  this->pending_requests_.clear();
  this->set_protocol_state_(ProtocolState::BOOTSTRAP);
  this->state_timer_.arm(millis(), BOOTSTRAP_TIMEOUT_MS);

  this->queue_envelope_frame_(wilo_protocol::build_bootstrap_mtu_req(), 25);
  this->queue_envelope_frame_(wilo_protocol::build_bootstrap_flags_req(), 25);
  this->queue_envelope_frame_(wilo_protocol::build_bootstrap_addr_req(), 25);
  this->queue_envelope_frame_(wilo_protocol::build_pin_request_frame(), 50, true, false);
}

void WiloBtComponent::queue_envelope_frame_(const std::vector<uint8_t> &payload, uint32_t delay_ms, bool is_pin_request,
                                            bool is_auth_frame) {
  OutgoingFrame frame;
  frame.payload = payload;
  frame.min_delay_ms = delay_ms;
  frame.is_pin_request = is_pin_request;
  frame.is_auth_frame = is_auth_frame;
  this->outgoing_frames_.push_back(std::move(frame));
}

void WiloBtComponent::queue_query_(const std::vector<uint16_t> &keys, RequestBucket bucket, bool high_priority) {
  if (keys.empty() || (!high_priority && this->outgoing_frames_.size() >= MAX_OUTGOING_QUEUE_SIZE)) {
    return;
  }
  OutgoingFrame frame;
  frame.message_id = this->next_message_id_++;
  frame.query_keys = keys;
  frame.bucket = bucket;
  frame.kind = RequestKind::QUERY;
  frame.track_response = true;
  frame.min_delay_ms = 120;
  frame.payload = wilo_protocol::build_query_frame(frame.message_id, keys, this->client_addr_);
  if (high_priority) frame.priority = wilo_protocol::Priority::READBACK;
  wilo_protocol::enqueue(this->outgoing_frames_, std::move(frame));
}

void WiloBtComponent::queue_failure_detail_read_(uint64_t failure_id) {
  if (this->outgoing_frames_.size() >= MAX_OUTGOING_QUEUE_SIZE) {
    return;
  }
  OutgoingFrame frame;
  frame.message_id = this->next_message_id_++;
  frame.query_keys = {wilo_protocol::KEY_FAILURE_DETAIL};
  frame.bucket = RequestBucket::STATIC_DATA;
  frame.kind = RequestKind::FAILURE_DETAIL;
  frame.failure_id = failure_id;
  frame.track_response = true;
  frame.min_delay_ms = 120;
  frame.payload = wilo_protocol::build_indexed_read_frame(frame.message_id, wilo_protocol::KEY_FAILURE_DETAIL,
                                                          failure_id, this->client_addr_);
  this->outgoing_frames_.push_back(std::move(frame));
}

void WiloBtComponent::queue_authentication_frame_() {
  if (this->session_pin_ > 9999) {
    ESP_LOGW(TAG, "Session PIN must be between 0000 and 9999.");
    return;
  }
  ESP_LOGI(TAG, "Sending session PIN authentication frame.");
  this->auth_requested_ = false;
  this->queue_envelope_frame_(wilo_protocol::build_auth_pin_frame(this->session_pin_), 150, false, true);
}

void WiloBtComponent::maybe_schedule_polls_() {
  const uint32_t now = millis();

  if (this->protocol_state_ == ProtocolState::WAIT_PIN && this->outgoing_frames_.empty()) {
    if (this->auth_requested_) {
      this->queue_authentication_frame_();
      return;
    }
    if (this->auto_authenticate_ && this->has_default_pin_ && !this->auto_auth_attempted_) {
      this->auto_auth_attempted_ = true;
      ESP_LOGI(TAG, "Auto-authenticating with configured module PIN (single attempt).");
      this->queue_authentication_frame_();
      return;
    }
  }

  if (this->protocol_state_ != ProtocolState::READY) {
    return;
  }

  if (!this->static_poll_done_) {
    this->queue_query_(std::vector<uint16_t>(METADATA_BATCH_KEYS.begin(), METADATA_BATCH_KEYS.end()),
                       RequestBucket::STATIC_DATA);
    for (uint16_t key : STATIC_SINGLE_KEYS) {
      this->queue_query_({key}, RequestBucket::STATIC_DATA);
    }
    this->static_poll_done_ = true;
    this->config_timer_.arm(now, 0);
    this->live_timer_.arm(now, 0);
  }

  if (this->config_timer_.expired(now)) {
    for (uint16_t key : CONFIG_SINGLE_KEYS) {
      this->queue_query_({key}, RequestBucket::STATIC_DATA);
    }
    this->config_timer_.arm(now, this->config_poll_interval_ms_);
  }

  if (this->live_timer_.expired(now)) {
    // Only schedule a new live round if the queue isn't already backed up
    if (this->outgoing_frames_.size() <= 16) {
      this->queue_query_(std::vector<uint16_t>(LIVE_BATCH_KEYS.begin(), LIVE_BATCH_KEYS.end()),
                         RequestBucket::LIVE_DATA);
      this->queue_query_(std::vector<uint16_t>(STATUS_BATCH_KEYS.begin(), STATUS_BATCH_KEYS.end()),
                         RequestBucket::LIVE_DATA);
      for (uint16_t key : LIVE_SINGLE_KEYS) {
        this->queue_query_({key}, RequestBucket::LIVE_DATA);
      }
      if (this->air_venting_active_) {
        this->queue_query_({wilo_protocol::KEY_AIR_VENTING_STATUS}, RequestBucket::STATIC_DATA);
        this->queue_query_({wilo_protocol::KEY_AIR_VENTING_REMAINING}, RequestBucket::STATIC_DATA);
      }
    }
    this->live_timer_.arm(now, this->update_interval_ms_);
  }
}

void WiloBtComponent::process_outgoing_queue_() {
  if (this->outgoing_frames_.empty()) {
    return;
  }
  if (this->protocol_state_ == ProtocolState::DISCONNECTED || this->tx_data_handle_ == 0) {
    return;
  }
  if (this->tx_credits_ == 0) {
    return;
  }
  const uint32_t now = millis();
  if (this->tx_timer_.waiting(now)) {
    return;
  }

  // Keep writes serialized even when responses are delayed. A late ACK
  // must never confirm a different, more recent control command.
  if (this->outgoing_frames_.front().kind == RequestKind::WRITE) {
    for (const auto &entry : this->pending_requests_)
      if (entry.second.kind == RequestKind::WRITE) return;
  }
  // The pump module may drop the link when more than one request is open.
  if (this->outgoing_frames_.front().track_response) {
    for (const auto &entry : this->pending_requests_)
      if (now - entry.second.sent_at_ms < REQUEST_IN_FLIGHT_TIMEOUT_MS) return;
  }
  OutgoingFrame frame = std::move(this->outgoing_frames_.front());
  this->outgoing_frames_.pop_front();

  // Check again at transmission. A newer external mode or a dropped
  // connection can invalidate the units while the frame waits for credits.
  if (frame.kind == RequestKind::WRITE && frame.query_keys.front() == wilo_protocol::KEY_SETPOINT_NORM &&
      !frame.setpoint.applicable(this->live_values_.find(wilo_protocol::KEY_CONTROL_MODE),
                                 this->static_values_.find(wilo_protocol::KEY_SETPOINT_MIN_MAP),
                                 this->static_values_.find(wilo_protocol::KEY_SETPOINT_MAX_MAP))) {
    ESP_LOGW(TAG, "Discarding queued setpoint after control mode or limits changed.");
    this->finish_write_(wilo_protocol::KEY_SETPOINT_NORM, false);
    return;
  }

  if (!this->send_tx_data_(frame.payload)) {
    this->outgoing_frames_.push_front(std::move(frame));
    this->tx_timer_.arm(now, 200);
    return;
  }

  this->tx_credits_--;
  if (this->debug_protocol_) {
    ESP_LOGD(TAG, "TX (credits left=%u): %s", this->tx_credits_,
             wilo_protocol::bytes_to_hex(frame.payload.data(), frame.payload.size()).c_str());
  }

  if (frame.track_response) {
    this->pending_requests_[frame.message_id] =
        PendingRequest{std::move(frame.query_keys), frame.bucket, frame.kind, frame.failure_id, now,
                       ++this->request_sequence_};
  } else if (frame.is_auth_frame) {
    this->set_protocol_state_(ProtocolState::AUTHENTICATING);
    this->state_timer_.arm(now, AUTH_TIMEOUT_MS);
  } else if (frame.is_pin_request && this->protocol_state_ == ProtocolState::BOOTSTRAP) {
    this->state_timer_.arm(now, BOOTSTRAP_TIMEOUT_MS);
  }

  this->tx_timer_.arm(now, frame.min_delay_ms);
}

void WiloBtComponent::queue_rx_credit_grant_(uint8_t count) {
  if (this->pending_rx_credit_writes_ < 64) {
    this->pending_rx_credit_writes_ = static_cast<uint16_t>(this->pending_rx_credit_writes_ + count);
  }
  this->process_rx_credit_queue_();
}

void WiloBtComponent::process_rx_credit_queue_() {
  if (this->pending_rx_credit_writes_ == 0 || this->rx_credit_in_flight_) {
    return;
  }
  if (this->rx_credit_retry_timer_.waiting(millis())) {
    return;
  }
  if (this->protocol_state_ == ProtocolState::DISCONNECTED || this->tx_credits_handle_ == 0) {
    return;
  }
  if (this->send_tx_credit_grant_()) {
    this->pending_rx_credit_writes_--;
  }
}

void WiloBtComponent::expire_stale_requests_() {
  const uint32_t now = millis();
  for (auto it = this->pending_requests_.begin(); it != this->pending_requests_.end();) {
    if ((now - it->second.sent_at_ms) >= REQUEST_STALE_TIMEOUT_MS) {
      const auto &pending = it->second;
      if (pending.kind == RequestKind::WRITE && !pending.query_keys.empty()) {
        ESP_LOGW(TAG, "No acknowledgement for write to 0x%04X. Requesting readback.", pending.query_keys.front());
        this->finish_write_(pending.query_keys.front(), false);
      } else if (this->debug_protocol_) {
        ESP_LOGW(TAG, "Expiring unanswered CoAP request mid=0x%04X", it->first);
      }
      it = this->pending_requests_.erase(it);
      // A completely silent pump may have run out of credits.
      if (++this->expired_without_data_ >= SILENT_REQUESTS_BEFORE_REFILL) {
        ESP_LOGW(TAG, "No data from pump after %u expired requests, granting new RX credits.",
                 this->expired_without_data_);
        this->expired_without_data_ = 0;
        this->queue_rx_credit_grant_(1);
      }
    } else {
      ++it;
    }
  }
}

void WiloBtComponent::handle_indicate_(const uint8_t *data, size_t len) {
  if (len == 0) {
    return;
  }
  const uint8_t granted = data[0];
  const uint16_t updated = static_cast<uint16_t>(this->tx_credits_) + granted;
  this->tx_credits_ = static_cast<uint8_t>(std::min<uint16_t>(updated, 255));

  if (this->debug_protocol_) {
    ESP_LOGD(TAG, "RX indicate TX credits +%u (total=%u): %s", granted, this->tx_credits_,
             wilo_protocol::bytes_to_hex(data, len).c_str());
  }

  if (this->protocol_state_ == ProtocolState::FLOW_INIT && !this->got_initial_tx_credits_) {
    this->got_initial_tx_credits_ = true;
    if (this->initial_credit_writes_completed_ < wilo_protocol::WILO_INITIAL_RX_CREDIT_WRITES &&
        this->pending_rx_credit_writes_ == 0 && !this->rx_credit_in_flight_) {
      this->queue_rx_credit_grant_(1);
    }
  }
}

void WiloBtComponent::handle_notify_chunk_(const uint8_t *data, size_t len) {
  if (len == 0) {
    return;
  }
  if (this->debug_protocol_) {
    ESP_LOGD(TAG, "RX notify (%u B): %s", static_cast<unsigned>(len), wilo_protocol::bytes_to_hex(data, len).c_str());
  }

  wilo_protocol::WiloEnvelope env;
  const auto result = this->receiver_.feed(data, len, millis(), &env);
  if (result == wilo_protocol::NotificationReceiver::Result::COMPLETE)
    this->process_complete_envelope_(env);
  else if (result == wilo_protocol::NotificationReceiver::Result::INVALID)
    ESP_LOGW(TAG, "Discarding inconsistent Wilo notification.");
}

void WiloBtComponent::process_complete_envelope_(const wilo_protocol::WiloEnvelope &env) {
  if (env.channel == wilo_protocol::WILO_CHANNEL_TRANSPORT || env.channel == wilo_protocol::WILO_CHANNEL_AUTH) {
    const auto reply = wilo_protocol::parse_bootstrap_or_auth_reply(env);
    switch (reply.kind) {
      case wilo_protocol::BootstrapReply::Kind::MAX_FRAME_SIZE:
        this->max_frame_size_ = reply.value16;
        ESP_LOGD(TAG, "Pump negotiated max_frame_size=%u", this->max_frame_size_);
        break;
      case wilo_protocol::BootstrapReply::Kind::TRANSPORT_FLAGS:
        ESP_LOGD(TAG, "Pump transport flags=0x%04X", reply.value16);
        break;
      case wilo_protocol::BootstrapReply::Kind::CLIENT_ADDRESS:
        this->client_addr_ = reply.value8;
        ESP_LOGI(TAG, "Pump assigned CoAP client address 0x%02X", this->client_addr_);
        break;
      case wilo_protocol::BootstrapReply::Kind::PIN_REQUIRED:
        ESP_LOGI(TAG, "Pump is displaying a 4-digit session PIN (status=0x%02X). Enter it in HA and press Authenticate.",
                 reply.value8);
        this->state_timer_.clear();
        if (this->protocol_state_ == ProtocolState::BOOTSTRAP || this->protocol_state_ == ProtocolState::AUTHENTICATING) {
          this->set_protocol_state_(ProtocolState::WAIT_PIN);
        }
        break;
      case wilo_protocol::BootstrapReply::Kind::AUTH_SUCCESS:
        ESP_LOGI(TAG, "Session authenticated! Starting telemetry polling.");
        this->state_timer_.clear();
        this->set_protocol_state_(ProtocolState::READY);
        break;
      case wilo_protocol::BootstrapReply::Kind::AUTH_ERROR:
        ESP_LOGW(TAG, "Pump rejected session PIN (code=0x%02X). Check PIN and retry.", reply.value8);
        this->state_timer_.clear();
        this->set_protocol_state_(ProtocolState::WAIT_PIN);
        break;
      case wilo_protocol::BootstrapReply::Kind::UNKNOWN:
        ESP_LOGD(TAG, "Unhandled control envelope ch=0x%02X payload=%s", env.channel,
                 wilo_protocol::bytes_to_hex(env.payload.data(), env.payload.size()).c_str());
        break;
    }
    return;
  }

  if (env.channel != wilo_protocol::WILO_CHANNEL_COAP) {
    return;
  }

  wilo_protocol::CoapMessage coap;
  if (!wilo_protocol::parse_coap_message(env.payload.data(), env.payload.size(), &coap)) {
    ESP_LOGW(TAG, "Failed to parse CoAP message from Wilo notify frame.");
    return;
  }

  auto pending_it = this->pending_requests_.find(coap.message_id);

  if (pending_it == this->pending_requests_.end()) return;
  const auto &keys = pending_it->second.query_keys;
  // The two-byte CoAP token echoes the requested key (F000 for batch reads).
  // An empty ACK or unrelated response cannot settle a pending command.
  if (keys.empty() || !coap.answers(keys.size() == 1 ? keys.front() : wilo_protocol::WILO_BATCH_KEY)) return;
  if (pending_it->second.kind == RequestKind::WRITE) {
    const uint16_t key = pending_it->second.query_keys.front();
    this->pending_requests_.erase(pending_it);
    if (coap.is_success()) {
      ESP_LOGD(TAG, "Write to 0x%04X acknowledged. Requesting readback.", key);
    } else {
      ESP_LOGW(TAG, "CoAP write to 0x%04X rejected (%u.%02u, mid=0x%04X)", key,
               coap.code_class(), coap.code_detail(), coap.message_id);
    }
    this->finish_write_(key, coap.is_success());
    return;
  }

  wilo_protocol::CborValue decoded;
  if (!coap.is_success() || coap.payload.empty() ||
      !wilo_protocol::decode_cbor(coap.payload.data(), coap.payload.size(), &decoded)) {
    ESP_LOGD(TAG, "No usable value for CoAP request mid=0x%04X", coap.message_id);
    if (pending_it->second.kind == RequestKind::QUERY)
      this->store_response_(pending_it->second, wilo_protocol::CborValue{});
    this->pending_requests_.erase(pending_it);
    return;
  }
  this->process_query_response_(coap.message_id, decoded);
}

void WiloBtComponent::process_query_response_(uint16_t message_id, const wilo_protocol::CborValue &value) {
  auto it = this->pending_requests_.find(message_id);
  if (it == this->pending_requests_.end()) {
    if (this->debug_protocol_) {
      ESP_LOGD(TAG, "Received CoAP response for unknown/expired mid=0x%04X", message_id);
    }
    return;
  }

  if (it->second.kind == RequestKind::FAILURE_DETAIL) {
    const uint64_t failure_id = it->second.failure_id;
    this->pending_requests_.erase(it);
    if (this->active_failure_ids_.count(failure_id) == 0) return;  // cleared before its detail arrived
    wilo_protocol::FailureDetail detail;
    if (wilo_protocol::parse_failure_detail(value, &detail)) {
      this->failure_details_[failure_id] = detail;
      ESP_LOGW(TAG, "Decoded active pump %s code %u (id=%llu)", detail.is_error ? "ERROR" : "WARNING",
               static_cast<unsigned>(detail.trouble_code), static_cast<unsigned long long>(failure_id));
    } else if (this->debug_protocol_) {
      ESP_LOGD(TAG, "Could not parse 0x0C8C failure detail for id=%llu: %s",
               static_cast<unsigned long long>(failure_id), wilo_protocol::cbor_to_json(value).c_str());
    }
    this->publish_alarm_entities_();
    return;
  }

  PendingRequest query = std::move(it->second);
  this->pending_requests_.erase(it);
  this->store_response_(query, value);
}

void WiloBtComponent::store_response_(const PendingRequest &query, const wilo_protocol::CborValue &value) {
  const auto &keys = query.query_keys;
  if (keys.empty()) return;
  const auto key = keys.front();
  const bool live = query.bucket == RequestBucket::LIVE_DATA;
  auto &cache = live ? this->live_values_ : this->static_values_;
  const bool periodic = live ||
      std::find(CONFIG_SINGLE_KEYS.begin(), CONFIG_SINGLE_KEYS.end(), key) != CONFIG_SINGLE_KEYS.end();

  const auto *previous = this->live_values_.find(wilo_protocol::KEY_CONTROL_MODE);
  const bool knew_mode = previous != nullptr && previous->type == wilo_protocol::CborValue::Type::UNSIGNED;
  const uint64_t old_mode = knew_mode ? previous->unsigned_value : 0;
  if (!cache.update(keys, value, query.sequence, millis(), periodic)) return;
  if (keys.size() == 1 && key == wilo_protocol::KEY_CONTROL_MODE) {
    const auto *mode = cache.find(key);
    if (mode != nullptr && mode->type == wilo_protocol::CborValue::Type::UNSIGNED) {
      this->mode_change_.observe(mode->unsigned_value);
      // An external mode change also changes the unit of the normalized setpoint.
      if (!knew_mode || old_mode != mode->unsigned_value)
        this->live_values_.invalidate(wilo_protocol::KEY_SETPOINT_NORM, query.sequence);
    } else {
      this->live_values_.invalidate(wilo_protocol::KEY_SETPOINT_NORM, query.sequence);
    }
  }
  if (keys.size() == 1 && key == wilo_protocol::KEY_ACTIVE_ALARMS) {
    if (const auto *alarms = cache.find(key)) this->handle_active_alarms_list_(*alarms);
    this->publish_alarm_entities_();
  }
  this->publish_decoded_sensors_();
  this->publish_raw_json_();
}

void WiloBtComponent::expire_measurements_(uint32_t now) {
  if (this->protocol_state_ != ProtocolState::READY || this->expiry_timer_.waiting(now)) return;
  this->expiry_timer_.arm(now, 1000);
  if (this->mode_change_.confirmation.expired(now)) {
    ESP_LOGW(TAG, "Control mode change not confirmed. Reading the current settings again.");
    this->mode_change_.confirmation.clear();
    this->reset_mode_inputs_();
    this->queue_write_readback_(wilo_protocol::KEY_CONTROL_MODE);
  }
  // Only a reply for a key refreshes its age. Unrelated responses and a
  // connected but silent device must not keep old process values alive.
  const auto ttl = [](uint32_t interval) {
    return std::max<uint32_t>(REQUEST_STALE_TIMEOUT_MS, std::min<uint32_t>(interval, UINT32_MAX / 3U) * 3U);
  };
  const bool live_expired = this->live_values_.expire(now, ttl(this->update_interval_ms_));
  const bool config_expired = this->static_values_.expire(now, ttl(this->config_poll_interval_ms_));
  if (live_expired || config_expired) {
    this->publish_decoded_sensors_();
    if (config_expired) this->publish_alarm_entities_();
    this->publish_raw_json_();
  }
}

void WiloBtComponent::handle_active_alarms_list_(const wilo_protocol::CborValue &alarms) {
  if (alarms.type != wilo_protocol::CborValue::Type::ARRAY) {
    return;
  }

  std::set<uint64_t> current_ids;
  for (const auto &item : alarms.array_values) {
    if (item.type == wilo_protocol::CborValue::Type::UNSIGNED) {
      current_ids.insert(item.unsigned_value);
    }
  }

  // Remove cleared failure details
  for (auto it = this->failure_details_.begin(); it != this->failure_details_.end();) {
    if (current_ids.find(it->first) == current_ids.end()) {
      it = this->failure_details_.erase(it);
    } else {
      ++it;
    }
  }

  // Fetch 0x0C8C details for any newly reported failure IDs
  for (uint64_t id : current_ids) {
    if (this->failure_details_.find(id) == this->failure_details_.end()) {
      this->queue_failure_detail_read_(id);
    }
  }
  this->active_failure_ids_ = std::move(current_ids);
}

const wilo_protocol::CborValue *WiloBtComponent::find_cached_value_(uint16_t key) const {
  if (key == wilo_protocol::KEY_CONTROL_MODE && this->mode_change_.locked()) return nullptr;
  if (key == wilo_protocol::KEY_SETPOINT_NORM && (this->mode_change_.locked() || this->setpoint_writes_ != 0))
    return nullptr;
  if (const auto *value = this->live_values_.find(key)) return value;
  return this->static_values_.find(key);
}

void WiloBtComponent::publish_decoded_sensors_() {
  auto find_val = [this](uint16_t key) -> const wilo_protocol::CborValue * { return this->find_cached_value_(key); };

  // Text metadata
  if (this->device_name_text_sensor_ != nullptr) {
    if (const auto *v = find_val(wilo_protocol::KEY_DEVICE_NAME);
        v != nullptr && v->type == wilo_protocol::CborValue::Type::STRING) {
      this->device_name_text_sensor_->publish_state(v->string_value);
    }
  }
  if (this->pump_type_text_sensor_ != nullptr) {
    if (const auto *v = find_val(wilo_protocol::KEY_PUMP_TYPE);
        v != nullptr && v->type == wilo_protocol::CborValue::Type::STRING) {
      this->pump_type_text_sensor_->publish_state(v->string_value);
    }
  }
  if (this->serial_number_text_sensor_ != nullptr) {
    if (const auto *v = find_val(wilo_protocol::KEY_SERIAL_NUMBER);
        v != nullptr && v->type == wilo_protocol::CborValue::Type::STRING) {
      this->serial_number_text_sensor_->publish_state(v->string_value);
    }
  }
  if (this->software_version_text_sensor_ != nullptr) {
    if (const auto *v = find_val(wilo_protocol::KEY_SOFTWARE_VERSION);
        v != nullptr && v->type == wilo_protocol::CborValue::Type::UNSIGNED) {
      this->software_version_text_sensor_->publish_state(wilo_protocol::format_software_version(v->unsigned_value));
    }
  }

  // Never re-publish an old measurement merely because a different
  // register was read. Publish NaN once on loss and accept the first finite
  // reading after that, even if it equals the value before the loss.
  const auto publish_value = [](auto *entity, float value) {
    if (entity == nullptr) return;
    if (!entity->has_state() || std::isfinite(entity->state) != std::isfinite(value) ||
        (std::isfinite(value) && entity->state != value))
      entity->publish_state(value);
  };
  const auto publish_raw = [&](sensor::Sensor *sensor, uint16_t key, auto decode) {
    if (sensor == nullptr) return;
    const auto *v = find_val(key);
    const bool available = v != nullptr && v->type == wilo_protocol::CborValue::Type::UNSIGNED &&
                           v->unsigned_value < wilo_protocol::WILO_INVALID_U32;
    publish_value(sensor, available ? static_cast<float>(decode(v->unsigned_value)) : NAN);
  };
  const auto unscaled = [](uint64_t raw) { return static_cast<double>(raw); };
  publish_raw(this->flow_rate_sensor_, wilo_protocol::KEY_ACTUAL_FLOW, wilo_protocol::decode_biased_u32_q10);
  publish_raw(this->differential_pressure_sensor_, wilo_protocol::KEY_ACTUAL_HEAD, wilo_protocol::decode_u16_q10);
  publish_raw(this->medium_temperature_sensor_, wilo_protocol::KEY_MEDIUM_TEMP, [](uint64_t raw) {
    double celsius = NAN;
    wilo_protocol::decode_medium_temp_c(raw, &celsius);
    return celsius;
  });
  publish_raw(this->power_sensor_, wilo_protocol::KEY_ELECTRICAL_POWER, wilo_protocol::decode_power_watts);
  publish_raw(this->energy_sensor_, wilo_protocol::KEY_ELECTRICAL_ENERGY, wilo_protocol::decode_energy_kwh);
  publish_raw(this->speed_sensor_, wilo_protocol::KEY_MOTOR_SPEED, wilo_protocol::decode_biased_u16_q1);
  publish_raw(this->operating_hours_sensor_, wilo_protocol::KEY_OPERATING_SECONDS, wilo_protocol::decode_operating_hours);
  publish_raw(this->max_head_sensor_, wilo_protocol::KEY_MAX_HEAD, wilo_protocol::decode_biased_u32_q10);
  publish_raw(this->max_flow_sensor_, wilo_protocol::KEY_MAX_FLOW, wilo_protocol::decode_biased_u32_q10);
  publish_raw(this->pump_status_code_sensor_, wilo_protocol::KEY_INSTALLATION_TYPE, unscaled);
  publish_raw(this->air_venting_remaining_sensor_, wilo_protocol::KEY_AIR_VENTING_REMAINING, unscaled);

  // Sync switches with true pump state
  if (this->pump_run_switch_ != nullptr) {
    if (const auto *v = find_val(wilo_protocol::KEY_PUMP_OPERATION_MODE);
        v != nullptr && v->type == wilo_protocol::CborValue::Type::UNSIGNED) {
      this->pump_run_switch_->publish_state(v->unsigned_value == 1);
    }
  }
  if (this->night_setback_switch_ != nullptr) {
    if (const auto *v = find_val(wilo_protocol::KEY_NIGHT_SETBACK);
        v != nullptr && v->type == wilo_protocol::CborValue::Type::UNSIGNED) {
      this->night_setback_switch_->publish_state(v->unsigned_value == 1);
    }
  }
  if (this->pressure_independent_valve_switch_ != nullptr) {
    if (const auto *v = find_val(wilo_protocol::KEY_PRESSURE_INDEPENDENT_VALVE);
        v != nullptr && v->type == wilo_protocol::CborValue::Type::UNSIGNED) {
      this->pressure_independent_valve_switch_->publish_state(v->unsigned_value == 1);
    }
  }

  // Air venting status (0x060F): CoAP AV.Status.Status == 4 means venting running (3 = idle/completed)
  if (const auto *v = find_val(wilo_protocol::KEY_AIR_VENTING_STATUS);
      v != nullptr && v->type == wilo_protocol::CborValue::Type::UNSIGNED) {
    this->air_venting_active_ = (v->unsigned_value == 4);
    if (this->air_venting_active_binary_sensor_ != nullptr) {
      this->air_venting_active_binary_sensor_->publish_state(this->air_venting_active_);
    }
    if (this->air_venting_switch_ != nullptr) {
      this->air_venting_switch_->publish_state(this->air_venting_active_);
    }
  }

  // Never display a requested mode as an actual pump setting.
  const auto *mode_val = find_val(wilo_protocol::KEY_CONTROL_MODE);
  const bool known_mode = mode_val != nullptr && mode_val->type == wilo_protocol::CborValue::Type::UNSIGNED &&
                          mode_val->unsigned_value < 255;
  const uint64_t mode = known_mode ? mode_val->unsigned_value : 255;
  const std::string mode_str = wilo_protocol::control_mode_to_string(mode);
  publish_value(this->control_mode_code_sensor_, known_mode ? static_cast<float>(mode) : NAN);
  if (this->control_mode_text_sensor_ != nullptr && this->control_mode_text_sensor_->state != mode_str)
    this->control_mode_text_sensor_->publish_state(mode_str);
  uint16_t check_mode = 0;
  if (this->control_mode_select_ != nullptr && wilo_protocol::control_mode_from_string(mode_str, &check_mode) &&
      (!this->control_mode_select_->has_state() || this->control_mode_select_->current_option() != mode_str))
    this->control_mode_select_->publish_state(mode_str);

  // 0x06F7 is expressed in RPM for n-const. Publish metres only in pressure modes.
  const auto *sp_val = find_val(wilo_protocol::KEY_SETPOINT_NORM);
  const auto *scale_map = find_val(wilo_protocol::KEY_SETPOINT_SCALE_MAP);
  const auto *min_map = find_val(wilo_protocol::KEY_SETPOINT_MIN_MAP);
  const auto *max_map = find_val(wilo_protocol::KEY_SETPOINT_MAX_MAP);
  double meters = NAN;
  float pct = NAN;
  if (wilo_protocol::has_manual_setpoint(mode) && sp_val != nullptr &&
      sp_val->type == wilo_protocol::CborValue::Type::UNSIGNED && sp_val->unsigned_value <= 16384) {
    pct = static_cast<float>(wilo_protocol::decode_setpoint_percent(sp_val->unsigned_value));
    if (scale_map != nullptr)
      wilo_protocol::compute_physical_setpoint(sp_val->unsigned_value, mode, *scale_map, &meters);
  }
  publish_value(this->setpoint_sensor_, static_cast<float>(meters));
  publish_value(this->setpoint_percent_sensor_, pct);
  uint16_t raw = 0;
  const bool writable = wilo_protocol::encode_percent_setpoint(pct, mode, min_map, max_map, &raw);
  publish_value(this->setpoint_percent_control_number_, writable ? std::round(pct) : NAN);
  publish_value(this->setpoint_control_number_, writable ? std::round(static_cast<float>(meters) * 10) / 10 : NAN);
}

void WiloBtComponent::publish_alarm_entities_() {
  // Authoritative fault & warning state ONLY from 0x0C8B (Failure.List) + 0x0C8C (FailureDetail)
  const auto *alarms = this->find_cached_value_(wilo_protocol::KEY_ACTIVE_ALARMS);
  if (alarms == nullptr || alarms->type != wilo_protocol::CborValue::Type::ARRAY) {
    this->active_failure_ids_.clear();
    this->failure_details_.clear();
    if (this->active_alarms_text_sensor_ != nullptr)
      this->active_alarms_text_sensor_->publish_state("Unbekannt");
    return;
  }

  std::vector<wilo_protocol::FailureDetail> details;
  bool has_error = false;
  bool has_warning = false;
  size_t unresolved = 0;

  for (uint64_t id : this->active_failure_ids_) {
    auto it = this->failure_details_.find(id);
    if (it != this->failure_details_.end()) {
      details.push_back(it->second);
      if (it->second.is_error) {
        has_error = true;
      } else {
        has_warning = true;
      }
    } else {
      unresolved++;
      has_error = true;  // Treat unresolved active failure ID conservatively until 0x0C8C returns
    }
  }

  if (this->active_fault_binary_sensor_ != nullptr) {
    this->active_fault_binary_sensor_->publish_state(has_error);
  }
  if (this->active_warning_binary_sensor_ != nullptr) {
    this->active_warning_binary_sensor_->publish_state(has_warning);
  }
  if (this->active_alarms_text_sensor_ != nullptr) {
    this->active_alarms_text_sensor_->publish_state(wilo_protocol::format_failure_summary(details, unresolved));
  }
}

void WiloBtComponent::publish_raw_json_() {
  // Keep text_sensor states strictly <= 250 chars so Home Assistant never rejects them (>255 limit)
  if (this->raw_static_json_text_sensor_ != nullptr) {
    this->raw_static_json_text_sensor_->publish_state(
        wilo_protocol::key_map_to_compact_json(this->static_values_.values(), 250, true));
  }
  if (this->raw_live_json_text_sensor_ != nullptr) {
    this->raw_live_json_text_sensor_->publish_state(
        wilo_protocol::key_map_to_compact_json(this->live_values_.values(), 250, true));
  }
}

bool WiloBtComponent::send_tx_data_(const std::vector<uint8_t> &payload) {
  auto *client = this->parent();
  if (client == nullptr || this->tx_data_handle_ == 0 || client->get_conn_id() == esp32_ble_client::UNSET_CONN_ID) {
    return false;
  }
  const esp_err_t err = esp_ble_gattc_write_char(client->get_gattc_if(), client->get_conn_id(), this->tx_data_handle_,
                                                 payload.size(), const_cast<uint8_t *>(payload.data()),
                                                 ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "TX data write failed (err=%d).", err);
    return false;
  }
  return true;
}

bool WiloBtComponent::send_tx_credit_grant_() {
  auto *client = this->parent();
  if (client == nullptr || this->tx_credits_handle_ == 0 || client->get_conn_id() == esp32_ble_client::UNSET_CONN_ID) {
    return false;
  }
  uint8_t credit = this->protocol_state_ == ProtocolState::FLOW_INIT ? wilo_protocol::WILO_RX_CREDIT_GRANT
                                                                     : RX_CREDIT_REFILL;
  const esp_err_t err =
      esp_ble_gattc_write_char(client->get_gattc_if(), client->get_conn_id(), this->tx_credits_handle_, sizeof(credit),
                               &credit, ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "RX credit grant write failed (err=%d).", err);
    return false;
  }
  this->rx_credit_in_flight_ = true;
  return true;
}

}  // namespace wilo_bt
}  // namespace esphome

#endif
