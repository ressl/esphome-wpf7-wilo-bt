// Host-side C++17 unit tests for WPF 7 / WPM i thermodynamic, relay, and COP logic.
// Compile & run:
//   c++ -std=c++17 -Wall -Wextra -Werror tests/test_wpf7_logic.cpp -o /tmp/test_wpf7_logic && /tmp/test_wpf7_logic

#include "../esphome/heatpump-include/ha-stiebel-control/wpf7_logic.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>

namespace {

using namespace wpf7;

void assert_near(double actual, double expected, double tol) {
  if (std::isnan(actual) || std::fabs(actual - expected) > tol) {
    std::cerr << "Expected " << expected << " +- " << tol << ", got " << actual << "\n";
    assert(false);
  }
}

void test_r410a_saturation_curve() {
  // Reference points from NIST Chemistry WebBook R410A saturation table (P_gauge = P_abs - 1.01325 bar):
  //   0 degC -> 8.00 bar(abs) =  6.99 bar(g)
  //  10 degC -> 10.88 bar(abs) =  9.87 bar(g)
  //  20 degC -> 14.48 bar(abs) = 13.47 bar(g)
  //  35 degC -> 21.37 bar(abs) = 20.36 bar(g)
  //  50 degC -> 30.65 bar(abs) = 29.64 bar(g)
  assert_near(r410aCondensingTempC(6.99f), 0.0, 0.15);
  assert_near(r410aCondensingTempC(9.87f), 10.0, 0.15);
  assert_near(r410aCondensingTempC(13.47f), 20.0, 0.15);
  assert_near(r410aCondensingTempC(20.36f), 35.0, 0.15);
  assert_near(r410aCondensingTempC(29.64f), 50.0, 0.15);

  // Out-of-range / NaN guards
  assert(std::isnan(r410aCondensingTempC(NAN)));
  assert(std::isnan(r410aCondensingTempC(0.4f)));
  assert(std::isnan(r410aCondensingTempC(49.0f)));
}

void test_relay_bitmask_decoding() {
  // Standby: only heating circuit pump active
  assert(!relaisVerdichterOn(0x0020));
  assert(relaisKlartext(0x0020) == "Heizkreispumpe");
  assert(relaisKlartext(0x0000) == "Alle aus");

  // Single bit 2 or 3 must NOT count as compressor on (AreAllBitsSet(0x000C))
  assert(!relaisVerdichterOn(0x0004));
  assert(!relaisVerdichterOn(0x0008));

  // Brine pump active without a compressor relay
  assert(!relaisVerdichterOn(0x0120));
  assert(relaisKlartext(0x0120) == "Quellenpumpe, Heizkreispumpe");

  // Live heating run observed on WPF 7 (0x016C = bits 2,3,5,6,8)
  assert(relaisVerdichterOn(0x016C));
  assert(relaisKlartext(0x016C) == "Verdichter, Quellenpumpe, Pufferladepumpe, Heizkreispumpe");

  // Backup heater stage 1 + 2
  assert(relaisKlartext(0x0003) == "DHC1, DHC2");
}

void test_thermal_power_and_cop() {
  // Live run verification: Q = 0.90 m3/h, dT = 6.12 K, P_el = 1875 W
  constexpr double flow_m3h = 0.90;
  constexpr double delta_t = 6.12;
  constexpr double p_el_w = 1875.0;
  double q_kw = thermalPower(Compressor::ON, flow_m3h, 30 + delta_t, 30);
  double cop = systemCop(q_kw, p_el_w);
  assert_near(q_kw, 6.4058, 0.01);
  assert_near(cop, 3.416, 0.01);
}

void test_measurement_validity() {
  assert(!readingChanged(NAN, NAN, 0.05f));
  assert(readingChanged(NAN, 1.2f, 0.05f));
  assert(readingChanged(1.2f, NAN, 0.05f));
  assert(!readingChanged(1.2f, 1.21f, 0.05f));
  assert(compressor(true, 0x0001, 3000) == Compressor::OFF);
  assert(compressor(true, 0x0002, 3000) == Compressor::OFF);
  assert(compressor(true, 0x000f, NAN) == Compressor::ON);
  assert(compressor(true, 0, 351) == Compressor::ON);
  assert(compressor(false, 0x000c, 15) == Compressor::OFF);
  assert(compressor(false, 0, 210) == Compressor::ON);
  assert(compressor(false, 0x000c, NAN) == Compressor::UNKNOWN);
  assert(thermalPower(Compressor::ON, 0, 40, 30) == 0);
  assert_near(thermalPower(Compressor::ON, 0.01f, 40, 30), 0.1163, 0.0001);
  assert(std::isnan(temperatureDelta(-51, 30)));
  assert(std::isnan(temperatureDelta(30, NAN)));
  assert(temperatureDelta(35, 30) == 5);
  assert(std::isnan(thermalPower(Compressor::ON, 0.9f, NAN, 30)));
  assert(std::isnan(thermalPower(Compressor::UNKNOWN, 0.9f, 35, 30)));
  assert(thermalPower(Compressor::OFF, NAN, NAN, NAN) == 0);
  assert(std::isnan(systemCop(5, NAN)));

  Stamp sample;
  sample.mark(UINT32_MAX - 4);
  assert(!sample.expire(4, 10));
  assert(sample.expire(5, 10));
  assert(!sample.expire(6, 10));
}

void test_flow_guard() {
  FlowGuard guard;
  assert(!guard.update(0, true, false, 0.7f));
  assert(!guard.update(10000, true, false, 0.76f));  // interrupt the low period
  assert(!guard.update(15000, true, false, 0.7f));
  assert(!guard.update(29999, true, false, 0.7f));
  assert(guard.update(30000, true, false, 0.7f));
  assert(guard.update(35000, true, false, NAN));     // loss is not recovery
  assert(guard.update(40000, false, false, NAN));    // stale relays
  assert(guard.update(45000, true, false, 0.77f));
  assert(!guard.update(50000, true, false, 0.78f));
  assert(!guard.update(55000, true, false, 0));
  assert(guard.update(70000, true, false, 0));
  assert(!guard.update(75000, false, true, NAN));
}

void test_write_readback() {
  PendingWrite pending;
  assert(!pending.needed(210, 210, 0));
  pending.record(220, 0);
  assert(!pending.needed(220, 210, 1));
  assert(pending.needed(210, 210, 2));  // user immediately withdrew the command
  pending.record(210, 2);
  pending.observe(220);
  assert(pending.sent.valid);
  pending.observe(210);
  assert(!pending.sent.valid);
  pending.record(220, 100);
  assert(pending.needed(220, 210, 5100));
  // If that send failed, state must still allow a reversal to the cached value.
  assert(pending.needed(210, 210, 5200));

  SgState sg;
  assert(sg.valid(5));
  sg.request(3);
  assert(sg.valid(5));
  assert(sg.canWithdraw(2));
  sg.room = 210;
  assert(!sg.valid(5));  // one half of the baseline is missing
  sg.mode = 0;
  assert(!sg.valid(5));  // Never resume Notbetrieb as a baseline
  sg.mode = 2;
  ++sg.attempts;
  assert(sg.valid(5));
  SgState restored = sg;  // reboot after a partial write
  assert(!restored.canWithdraw(2));  // a CAN write might already have taken effect
  restored.request(2);    // withdrawal while the confirmed state still says Normal
  assert(restored.pending == 2 && restored.room == 210 && restored.mode == 2);
  restored.request(0);    // emergency stop preserves the original baseline
  assert(restored.valid(5) && restored.room == 210 && restored.mode == 2);
  restored.request(2);
  restored.confirm();
  assert(restored.valid(5) && restored.room == 0 && restored.mode == -1 && restored.pending == 0);
  sg.confirm();
  assert(sg.valid(5) && sg.state == 3 && sg.room == 210);
  sg.request(2);
  assert(sg.canWithdraw(3));
  sg.attempts = 3;
  assert(!sg.canWithdraw(3));
  assert(sg.valid(5) && sg.state == 3 && sg.pending == 2 && sg.mode == 2);

  ManagerPair feedback;
  feedback.begin(0);
  feedback.room = 210;
  assert(!feedback.complete(1));
  feedback.mode = 0;  // Notbetrieb
  assert(!feedback.complete(2));
  feedback.mode = 2;
  assert(feedback.matches(210, 2, 3));
  assert(!feedback.matches(220, 2, 3));
  feedback.begin(4);  // after a write both readings are required again
  feedback.mode = 3;
  assert(!feedback.complete(5));
  feedback.room = 220;
  assert(!feedback.matches(220, 3, 5004));
}

void test_clock() {
  assert(parseTime("23:59:59") && parseTime("00:00:00"));
  assert(!parseTime("24:00:00") && !parseTime("12:60:00") && !parseTime("01:00:60"));
  assert(!parseTime("01:02") && !parseTime("01:02:03!") && !parseTime("0x:10:00"));
  assert(parseDate("2024-02-29") && parseDate("2000-02-29"));
  assert(!parseDate("2023-02-29") && !parseDate("2026-04-31") && !parseDate("2026-13-01"));
  assert(!parseDate("1999-12-31") && !parseDate("2025-01-01x") && !parseDate("2025-01-0"));
  ClockSnapshot snapshot;
  auto capture = [&](int last_minute, int last_day) {
    const int fields[] = {31, 26, 12, 59, 23, 58, last_minute, last_day};
    uint32_t now = 0;
    for (int value : fields) {
      const char *field = snapshot.next();
      snapshot.sent(now);
      if (snapshot.accept(field, value, now + 100)) return true;
      if (!snapshot.started.valid) return false;
      now += 1000;
    }
    return false;
  };
  assert(capture(59, 31));
  assert(!capture(0, 31));  // minute boundary
  assert(!capture(59, 1));  // date boundary
  snapshot.sent(100);
  assert(!snapshot.accept("TAG", 31, 5100));
  assert(!snapshot.started.valid);
}

void test_scan() {
  uint8_t reply[] = {0xd2, 0, 0xfa, 0x0a, 0x20, 0, 0};
  assert(responseFor(reply, sizeof(reply), 0x680));
  assert(!responseFor(reply, 6, 0x680));
  reply[1] = 8;  // different receiver, same low three bits
  assert(!responseFor(reply, sizeof(reply), 0x680));
  reply[1] = 0;
  reply[0] = 0xd0;
  assert(!responseFor(reply, sizeof(reply), 0x680));
  assert(waitingForReply(4999, 0) && !waitingForReply(5000, 0));
  std::vector<ScanHit> cache;
  assert(rememberScanHit(cache, {0x180, 12, 2}, 1));
  assert(!rememberScanHit(cache, {0x480, 12, 3}, 1));
  assert(rememberScanHit(cache, {0x180, 12, 4}, 1) && cache.front().raw == 4);
  assert(rememberScanHit(cache, {0x180, 12, 0x8000}, 1) && cache.empty());
}

}  // namespace

int main() {
  test_r410a_saturation_curve();
  test_relay_bitmask_decoding();
  test_thermal_power_and_cop();
  test_measurement_validity();
  test_flow_guard();
  test_write_readback();
  test_clock();
  test_scan();
  std::cout << "All WPF 7 / WPM i C++ unit tests passed!\n";
  return 0;
}
