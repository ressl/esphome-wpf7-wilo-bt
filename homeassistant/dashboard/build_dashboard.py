#!/usr/bin/env python3
"""Build and optionally entity-validate the WPF 7 + Wilo Stratos PICO Home Assistant Sections dashboard."""
import json
import os
import re
import urllib.request

def load_ha_env():
    url = os.environ.get("HASS_URL", "").rstrip("/")
    token = os.environ.get("HASS_TOKEN", "")
    if not url or not token:
        raise RuntimeError("Set HASS_URL and HASS_TOKEN environment variables to validate against live Home Assistant.")
    return url, token

def tile(entity, name=None, cols=6, rows=1, features=None, features_pos=None, visibility=None, icon=None, color=None):
    c = {
        "type": "tile",
        "entity": entity,
        "grid_options": {"columns": cols, "rows": rows},
    }
    if name:
        c["name"] = name
    if icon:
        c["icon"] = icon
    if color:
        c["color"] = color
    if features:
        c["features"] = features
    if features_pos:
        c["features_position"] = features_pos
    if visibility:
        c["visibility"] = visibility
    return c

def heading(text, icon, style="title"):
    return {"type": "heading", "heading": text, "heading_style": style, "icon": icon}

def mcard(entity, primary, secondary, icon, color=None, cols=6, rows=1):
    c = {
        "type": "custom:mushroom-template-card",
        "entity": entity,
        "primary": primary,
        "secondary": secondary,
        "icon": icon,
        "tap_action": {"action": "more-info"},
        "grid_options": {"columns": cols, "rows": rows},
    }
    if color:
        c["color"] = color
    return c

S = "sensor.utility_room_stiebel_eltron_wpf_7_"
B = "binary_sensor.utility_room_stiebel_eltron_wpf_7_"
WP = "sensor.stiebel_eltron_wpf_7_"
DEMAND = "sensor.wpf7_gesamtanforderung"
COMPRESSOR = "binary_sensor.heizung_verdichter_lauft"
WILO_READY = "binary_sensor.wpf7_wilo_bereit"
WILO_LOW = B + "wp_durchfluss_zu_niedrig"
WILO_FLOW = S + "wilo_volumenstrom"
FLOW_RESERVE = "sensor.wpf7_durchflussreserve"
LAST_FLOW = "sensor.wpf7_durchfluss_zuletzt"
ROOM = "input_boolean.wpf7_raumfuehrung"
ROOM_MODE = "input_select.wpf7_raumfuehrung_modus"
REFERENCE = "sensor.wpf_7_fuhrungstemperatur"
LIVING = "sensor.living_room_climate_sensor_temperature"
TARGET = "input_number.wpf7_wohnzimmer_zieltemperatur"
DAY = "number.stiebel_eltron_wpf_7_raum_solltemperatur_tag"
NIGHT = "number.stiebel_eltron_wpf_7_raum_solltemperatur_nacht"
ROOM_PENDING = "input_boolean.wpf7_raumfuehrung_reset_pending"
WILO_PENDING = "input_boolean.wpf7_wilo_reset_pending"
MODE = "select.stiebel_eltron_wpf_7_betriebsmodus_auswahl"
SG = "select.utility_room_stiebel_eltron_wpf_7_sg_ready_zustand"
SG_ACTIVE = B + "sg_ready_eingriff_aktiv"
BALANCE = "sensor.wpf7_bilanz"
POWER = "sensor.wpf7_shelly_leistung"


def grid(label, icon, cards, span=1):
    section = {"type": "grid", "cards": [heading(label, icon), *cards]}
    if span > 1:
        section["column_span"] = span
    return section


def visible(entity, state="on"):
    return {"condition": "state", "entity": entity, "state": state}


def reading(entity, unit="", digits=1, missing="–"):
    """Format a numeric HA reading without presenting missing data as zero."""
    return (
        "{% set v = states('" + entity + "') %}"
        "{{ (('%." + str(digits) + "f' % (v | float)) | replace('.', ',')) ~ '"
        + unit + "' if is_number(v) else '" + missing + "' }}"
    )


def temperature(entity, name, icon="mdi:thermometer", color="blue"):
    return mcard(entity, name, reading(entity, " °C"), icon, color)


def note(entity, label, text, conditions, icon="mdi:alert-circle-outline", color="amber"):
    card = mcard(entity, label, text, icon, color, cols=12, rows="auto")
    card.update(visibility=conditions, multiline_secondary=True)
    if entity.startswith("input_boolean."):
        card.update(tap_action={"action": "none"}, icon_tap_action={"action": "none"})
    return card


def capacity_hint():
    return (
        "{% set h = states('sensor.utility_room_stiebel_eltron_wpf_7_wilo_sollwert') | float(none) %}"
        "{% if is_state('input_boolean.wpf7_wilo_mindestdurchfluss_schutz','off') %}Schutz ausgeschaltet"
        "{% elif not is_state('input_boolean.wpf7_wilo_mindestdurchfluss_schutz','on') %}Schutzstatus fehlt"
        "{% elif not is_state('binary_sensor.wpf7_wilo_bereit','on') or h is not number %}Förderhöhe nicht steuerbar"
        "{% elif h >= 3.45 %}Anhebung ausgeschöpft · {{ ('%.1f' % h) | replace('.', ',') }} m Soll"
        "{% else %}Automatische Anhebung bis 3,5 m möglich{% endif %}"
    )


def overview_header(reference):
    fresh = [
        B + "wp_" + name + "daten_aktuell"
        for name in ("relais", "regler", "brenner", "storungs")
    ]
    count = "{% set n = [" + ", ".join("states('" + e + "')" for e in fresh) + "] | select('eq','on') | list | count %}"
    operating = (
        "{% if is_state('binary_sensor.heizung_verdichter_lauft','on') %}Heizbetrieb"
        "{% elif is_state('sensor.wpf7_gesamtanforderung','Leerlauf') %}Leerlauf"
        "{% elif is_state('sensor.wpf7_gesamtanforderung','Betrieb') %}Anforderung"
        "{% else %}Status offen{% endif %}"
    )
    wilo_status = (
        "{% if is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_storung','on') %}Wilo · Störung"
        "{% elif is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_warnung','on') %}Wilo · Warnung"
        "{% elif is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_durchfluss_zu_niedrig','on') %}Wilo · Durchfluss"
        "{% elif is_state('binary_sensor.wpf7_wilo_bereit','on') %}Wilo · bereit"
        "{% else %}Wilo · prüfen{% endif %}"
    )
    cards = [
        mcard(DEMAND, operating,
              "{% set c = states('binary_sensor.heizung_verdichter_lauft') %}"
              "{{ 'Verdichter läuft' if c == 'on' else 'Verdichter aus' if c == 'off' else 'Verdichter unklar' }}",
              "mdi:heat-pump",
              "{{ 'deep-orange' if is_state('binary_sensor.heizung_verdichter_lauft','on') else "
              "'teal' if is_state('sensor.wpf7_gesamtanforderung','Leerlauf') else 'amber' }}"),
        mcard(reference, "Raum · Ist / Ziel", reading(reference) + " / " + reading(TARGET, " °C"),
              "mdi:home-thermometer-outline", "deep-orange"),
        mcard(POWER, "Stromaufnahme", reading(POWER, " W", 0, "Keine Messung"), "mdi:flash",
              "{{ 'amber' if is_number(states('sensor.wpf7_shelly_leistung')) else 'blue-grey' }}"),
        mcard(S + "can_state", "CAN-Daten",
              count + "{% if is_state('sensor.utility_room_stiebel_eltron_wpf_7_can_state','Läuft') %}"
              "{{ n }}/4 aktuell{% else %}Bus prüfen{% endif %}", "mdi:lan-connect",
              count + "{{ 'green' if n == 4 and is_state('sensor.utility_room_stiebel_eltron_wpf_7_can_state','Läuft') else 'amber' }}"),
        mcard(WILO_READY, wilo_status, reading(WILO_FLOW, " m³/h", 3, "Messung fehlt"), "mdi:pump",
              "{% if is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_storung','on') "
              "or is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_durchfluss_zu_niedrig','on') %}red"
              "{% elif is_state('binary_sensor.wpf7_wilo_bereit','on') "
              "and is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_warnung','off') "
              "and is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_storung','off') %}teal"
              "{% else %}amber{% endif %}"),
        mcard(SG, "SG Ready",
              "{% if is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_sg_ready_eingriff_aktiv','on') %}Eingriff aktiv"
              "{% elif not is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_sg_ready_eingriff_aktiv','off') %}Status offen"
              "{% else %}{{ states('select.utility_room_stiebel_eltron_wpf_7_sg_ready_zustand') }}{% endif %}",
              "mdi:solar-power", "{{ 'teal' if is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_sg_ready_eingriff_aktiv','off') "
              "and is_state('select.utility_room_stiebel_eltron_wpf_7_sg_ready_zustand','2 - Normal') else 'amber' }}"),
        note("sensor.wpf7_fehlertext", "WPM i prüfen",
             "{{ states('sensor.wpf7_fehlertext') if has_value('sensor.wpf7_fehlertext') else 'Störungsdaten fehlen' }}",
             [{"condition": "state", "entity": "sensor.wpf7_fehlertext", "state_not": "Keine Störung"}],
             "mdi:alert-octagon-outline", "red"),
        note(WILO_LOW, "Durchflussalarm · " + reading(WILO_FLOW, " m³/h", 3, "Messung fehlt"),
             capacity_hint(), [visible(WILO_LOW)], "mdi:waves-arrow-down", "red"),
        note("binary_sensor.wpf7_sollwertabweichung", "Tag und Nacht weichen ab",
             "Tag " + reading(DAY, " °C") + " · Nacht " + reading(NIGHT, " °C"),
             [visible("binary_sensor.wpf7_sollwertabweichung")], "mdi:thermometer-alert"),
        note(ROOM_PENDING, "Raumführung · Rückstellung offen",
             "Warte auf 21 °C für Tag und Nacht", [visible(ROOM_PENDING)], "mdi:timer-sand"),
        note(WILO_PENDING, "Wilo · Rückstellung offen",
             "Betriebssoll noch nicht bestätigt", [visible(WILO_PENDING)], "mdi:timer-sand"),
    ]
    return grid("Aktuell", "mdi:home-analytics", cards, span=3)


def leading_room(extra_rooms):
    """Name the coldest room only when fresh readings agree with the controller."""
    if not extra_rooms:
        return ""
    sensors = [(LIVING, "Wohnzimmer"), (extra_rooms[0], "Kinderzimmer"), (extra_rooms[1], "Bastelzimmer")]
    return (
        "{% if states('input_select.wpf7_raumfuehrung_modus').startswith('Kältester') %}"
        "{% set t = states('sensor.wpf_7_fuhrungstemperatur') | float(none) %}"
        "{% set matches = namespace(rooms=[]) %}"
        "{% for entity_id, label in " + repr(sensors) + " %}"
        "{% set room = expand(entity_id) | first | default(none) %}"
        "{% if room is not none and is_number(room.state) and 10 <= room.state | float <= 35 "
        "and (now() - room.last_reported).total_seconds() < 3600 and room.state | float | round(2) == t %}"
        "{% set matches.rooms = matches.rooms + [label] %}{% endif %}{% endfor %}"
        "{% if matches.rooms | count == 1 %} · {{ matches.rooms[0] }}{% endif %}{% endif %}"
    )


def room_section(extra_rooms):
    condition = (
        "{% if is_state('input_boolean.wpf7_raumfuehrung','off') %}Regelung aus"
        "{% elif not is_state('input_boolean.wpf7_raumfuehrung','on') %}Status offen"
        "{% elif not is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_sg_ready_eingriff_aktiv','off') "
        "or not is_state('select.utility_room_stiebel_eltron_wpf_7_sg_ready_zustand','2 - Normal') %}Pause · SG Ready"
        "{% elif not is_state('select.stiebel_eltron_wpf_7_betriebsmodus_auswahl','Automatik') %}Pause · Betriebsmodus"
        "{% elif not is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_reglerdaten_aktuell','on') "
        "or not is_state('sensor.utility_room_stiebel_eltron_wpf_7_can_state','Läuft') "
        "or not is_number(states('" + DAY + "')) or not is_number(states('" + NIGHT + "')) %}Warte auf Regler"
    )
    if extra_rooms:
        mode = (
            "{% set m = states('input_select.wpf7_raumfuehrung_modus') %}"
            "{% set n = state_attr('sensor.wpf_7_fuhrungstemperatur','anzahl_gueltig') | int(0) %}"
            "{{ 'Kältester Raum' if m.startswith('Kältester') else 'Mittelwert' if m.startswith('Mischung') "
            "else 'Wohnzimmer' if m == 'Nur Wohnzimmer' else 'Modus offen' }} · "
            "{{ n }}/{{ 1 if m == 'Nur Wohnzimmer' else 3 }} gültig"
        )
    else:
        mode = "Referenz · Wohnzimmer"
    reference = REFERENCE if extra_rooms else LIVING
    validity = (
        "state_attr('" + REFERENCE + "','anzahl_gueltig') | int(0) > 0" if extra_rooms else
        "has_value('" + LIVING + "') and (now() - states." + LIVING + ".last_reported).total_seconds() < 3600"
    )
    condition += ("{% elif not is_number(states('" + TARGET + "')) or not (10 <= states('" + reference
                  + "') | float(-1) <= 35 and " + validity + ") %}Messwert fehlt"
                  "{% else %}Regelung aktiv" + leading_room(extra_rooms) + "{% endif %}")
    cards = [
        mcard(ROOM_MODE if extra_rooms else ROOM, condition, mode, "mdi:thermostat",
              "teal", cols=12),
        tile(TARGET, "Zieltemperatur", cols=12, rows=2,
             features=[{"type": "numeric-input", "style": "buttons"}], features_pos="bottom"),
        temperature(LIVING, "Wohnzimmer"),
        {**mcard("input_number.wpf7_raumfuehrung_integral", "I-Anteil",
                 reading("input_number.wpf7_raumfuehrung_integral", " K", 2), "mdi:sigma", "blue-grey"),
         "tap_action": {"action": "none"}, "icon_tap_action": {"action": "none"}},
    ]
    if extra_rooms:
        cards.extend([temperature(extra_rooms[0], "Kinderzimmer"), temperature(extra_rooms[1], "Bastelzimmer")])
    # Show both readbacks even while the automation owns the setpoints.
    for sensor, number, name in [(WP + "raumsolltemp_i", DAY, "WPM · Tag"),
                                  (WP + "raumsolltemp_nacht", NIGHT, "WPM · Nacht")]:
        readback = temperature(sensor, name, "mdi:weather-sunny" if number == DAY else "mdi:weather-night")
        readback["visibility"] = [{"condition": "state", "entity": ROOM, "state_not": "off"}]
        cards.append(readback)
        cards.append(tile(number, name, visibility=[visible(ROOM, "off")]))
    return grid("Raumführung", "mdi:home-thermometer-outline", cards)


def standstill(cols=6):
    # WPM i register 0x01cc counts seconds. Existing firmware sends the raw
    # number tagged as minutes, including in the native HA history popup.
    entity = S + "verdichter_rest_stillstandszeit"
    card = mcard(
        entity, "Reststillstand",
        "{% set src = expand('" + entity + "') | first | default(none) %}"
        "{% set s = src.state | int(-1) if src is not none else -1 %}"
        "{% if s < 0 or not is_state('sensor.utility_room_stiebel_eltron_wpf_7_can_state','Läuft') "
        "or (s > 0 and (now() - src.last_reported).total_seconds() > 120) %}Messung fehlt"
        "{% elif s == 0 %}Keine Restzeit"
        "{% else %}{{ s // 60 }} min {{ '%02d' % (s % 60) }} s{% endif %}",
        "mdi:timer-sand", "blue-grey", cols=cols,
    )
    card.update(tap_action={"action": "none"}, icon_tap_action={"action": "none"})
    return card


def circuit_section():
    fault = "sensor.wpf7_fehlertext"
    relays = "{% set ok = is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_relaisdaten_aktuell','on') %}"
    dhc = (relays + "{% set a = states('binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_heizstab_stufe_1_dhc1') %}"
           "{% set b = states('binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_heizstab_stufe_2_dhc2') %}")
    return grid("Heizkreis", "mdi:radiator", [
        mcard(fault, "WPM i · {{ states('select.stiebel_eltron_wpf_7_betriebsmodus_auswahl') }}",
              "{{ states('sensor.wpf7_fehlertext') if has_value('sensor.wpf7_fehlertext') else 'Störungsdaten fehlen' }}",
              "mdi:heat-pump-outline",
              "{{ 'teal' if is_state('sensor.wpf7_fehlertext','Keine Störung') else 'amber' }}", cols=12),
        temperature(WP + "aussentemperatur", "Außen", "mdi:thermometer", "purple"),
        temperature(S + "quellen_isttemperatur_sole", "Sole", "mdi:thermometer-water", "cyan"),
        temperature(WP + "wp_vorlauf_ist", "Vorlauf", "mdi:thermometer-chevron-up", "deep-orange"),
        temperature(WP + "rucklauf_ist_temperatur", "Rücklauf", "mdi:thermometer-chevron-down"),
        mcard(WP + "delta_t_vorlauf_rucklauf", "Spreizung", reading(WP + "delta_t_vorlauf_rucklauf", " K", 2),
              "mdi:delta", "blue-grey"),
        temperature(WP + "puffersolltemperatur", "Puffer-Soll", "mdi:storage-tank", "teal"),
        mcard(B + "wp_heizstab_stufe_1_dhc1", "Heizstab",
              dhc + "{% if not ok or a not in ['on','off'] or b not in ['on','off'] %}Unbekannt"
              "{% elif a == 'on' and b == 'on' %}Stufe 1 + 2{% elif a == 'on' %}Stufe 1"
              "{% elif b == 'on' %}Stufe 2{% else %}Aus{% endif %}",
              "mdi:heating-coil", dhc + "{{ 'red' if ok and 'on' in [a,b] else 'blue-grey' }}"),
        standstill(),
        {**mcard(S + "relaisstatus_klartext", "Aktive Relais",
                 relays + "{{ states('sensor.utility_room_stiebel_eltron_wpf_7_relaisstatus_klartext') if ok else 'Unbekannt' }}",
                 "mdi:electric-switch", "blue-grey", cols=12, rows="auto"), "multiline_secondary": True},
    ])


def flow_history():
    data = ("{% set v = states('sensor.wpf7_durchfluss_zuletzt') %}"
            "{% set t = state_attr('sensor.wpf7_durchfluss_zuletzt','ende') | float(0) %}"
            "{% set minutes = state_attr('sensor.wpf7_durchfluss_zuletzt','minuten') | int(0) %}"
            "{% set valid = is_number(v) and minutes > 0 and 0 <= as_timestamp(now()) - t < 43200 %}")
    return mcard(
        LAST_FLOW, "Durchfluss unter Last",
        data + "{% if valid %}Ø {{ ('%.3f' % (v | float)) | replace('.', ',') }} m³/h · "
        "{{ minutes }} min bis {{ t | timestamp_custom('%H:%M') }}"
        "{% else %}Noch kein vollständiger 5-Minuten-Wert{% endif %}",
        "mdi:chart-timeline-variant",
        data + "{{ 'amber' if valid and v | float < 0.75 else 'blue' if valid else 'blue-grey' }}", cols=12,
    )


def pump_section():
    reserve = "{% set r = states('sensor.wpf7_durchflussreserve') %}"
    return grid("Hydraulik", "mdi:pump", [
        mcard(FLOW_RESERVE, "Reserve zur Warnschwelle",
              reserve + "{% if is_number(r) %}{{ ('%+.3f' % (r | float)) | replace('.', ',') }} m³/h · Grenze 0,750 m³/h"
              "{% elif is_state('sensor.wpf7_gesamtanforderung','Leerlauf') %}Im Leerlauf nicht bewertet"
              "{% else %}Keine aktuelle Lastmessung{% endif %}",
              "mdi:waves-arrow-right", reserve + "{{ 'amber' if is_number(r) and r|float < 0 "
              "else 'teal' if is_number(r) else 'blue-grey' }}", cols=12),
        mcard(S + "wilo_forderhohe", "Förderhöhe", reading(S + "wilo_forderhohe", " m", 2), "mdi:gauge", "cyan"),
        mcard(S + "wilo_sollwert", "Sollwert", reading(S + "wilo_sollwert", " m"), "mdi:target", "cyan"),
        mcard(S + "wilo_elektrische_leistung", "Leistung", reading(S + "wilo_elektrische_leistung", " W", 0),
              "mdi:flash", "cyan"),
        mcard(S + "wilo_drehzahl", "Drehzahl", reading(S + "wilo_drehzahl", " U/min", 0), "mdi:speedometer", "cyan"),
        flow_history(),
        mcard("input_number.wpf7_wilo_sollwert_betrieb", "Automatische Anhebung",
              "{% set h = states('input_number.wpf7_wilo_sollwert_betrieb') %}"
              "{% if not is_state('input_boolean.wpf7_wilo_mindestdurchfluss_schutz','on') %}Schutz nicht aktiv"
              "{% elif is_number(h) and h | float >= 3.45 %}Betrieb " + reading("input_number.wpf7_wilo_sollwert_betrieb", " m") +
              " · Automatik bis 3,5 m{% else %}" + capacity_hint() + "{% endif %}",
              "mdi:shield-check-outline",
              "{{ 'amber' if states('input_number.wpf7_wilo_sollwert_betrieb') | float(-1) >= 3.45 else 'blue-grey' }}", cols=12),
        mcard(S + "wilo_protokollstatus", "Wilo · {{ states('sensor.utility_room_stiebel_eltron_wpf_7_wilo_protokollstatus') }}",
              "{% if is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_authentifiziert','on') and "
              "is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_verbunden','on') %}"
              "Meldungen · {{ states('sensor.utility_room_stiebel_eltron_wpf_7_wilo_aktive_meldungen') }}"
              "{% else %}Keine Verbindung zur Pumpe{% endif %}", "mdi:bluetooth-connect",
              "{{ 'teal' if is_state('binary_sensor.wpf7_wilo_bereit','on') and "
              "is_state('sensor.utility_room_stiebel_eltron_wpf_7_wilo_aktive_meldungen','Keine') else 'amber' }}", cols=12),
    ])


def performance_section():
    cop = WP + "geschatzter_cop"
    return grid("Leistung & Taktung", "mdi:lightning-bolt-outline", [
        mcard(cop, "Live-COP",
              "{% if is_number(states('sensor.stiebel_eltron_wpf_7_geschatzter_cop')) %}"
              + reading(cop, "", 2) + " · {{ states('sensor.utility_room_stiebel_eltron_wpf_7_cop_volumenstrom_quelle') }}"
              "{% elif is_state('binary_sensor.heizung_verdichter_lauft','off') and "
              "is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_relaisdaten_aktuell','on') %}Standby"
              "{% else %}Messung fehlt{% endif %}", "mdi:gauge", "teal", cols=12),
        mcard(S + "warmeleistung_live", "Wärmeleistung", reading(S + "warmeleistung_live", " kW", 2), "mdi:fire", "deep-orange"),
        mcard(S + "wp_leistung_ohne_wilo", "WP ohne Wilo", reading(S + "wp_leistung_ohne_wilo", " W", 0), "mdi:flash", "amber"),
        tile("sensor.verdichter_laufzeit_heute", "Laufzeit heute"),
        tile("sensor.verdichter_starts_heute", "Starts heute"),
        tile("sensor.verdichter_laufzeit_gestern", "Laufzeit gestern"),
        mcard("binary_sensor.stiebel_eltron_wpf_7_evu_sperre_aktiv", "EVU-Sperre",
              "{% set x = states('binary_sensor.stiebel_eltron_wpf_7_evu_sperre_aktiv') %}"
              "{{ 'Aktiv' if x == 'on' else 'Aus' if x == 'off' else 'Unbekannt' }}", "mdi:transmission-tower",
              "{{ 'amber' if is_state('binary_sensor.stiebel_eltron_wpf_7_evu_sperre_aktiv','on') else 'blue-grey' }}"),
    ])


def energy_section():
    cards = []
    for period, label in (("tag", "heute"), ("monat", "Monat"), ("jahr", "Jahr")):
        for key, name, icon, color in (("strom", "Strom", "mdi:flash", "amber"),
                                       ("warme", "Wärme", "mdi:fire", "deep-orange")):
            entity = "sensor.heizung_" + key + "_" + period
            title = name + " " + label
            if period == "jahr":
                title = ("{% set t = as_timestamp(state_attr('" + entity + "','last_reset'), 0) %}"
                         + name + " {{ 'ab ' ~ (t | timestamp_custom('%d.%m.')) if t > 0 else 'Jahr' }}")
            cards.append(mcard(entity, title, reading(entity, " kWh", 2 if period == "tag" else 1), icon, color))
    cards.extend([
        mcard("sensor.wilo_strom_tag", "Wilo heute", reading("sensor.wilo_strom_tag", " kWh", 3), "mdi:pump", "cyan"),
        mcard("sensor.wilo_stromanteil_heute", "Wilo-Anteil",
              reading("sensor.wilo_stromanteil_heute", " %"), "mdi:percent", "cyan"),
    ])
    return grid("Energie", "mdi:lightning-bolt-circle", cards)


def efficiency_section():
    cards = []
    now_valid = ("{% set ok = state_attr('sensor.wpf7_bilanz','bis') == ((now().date() - timedelta(days=1)) | string) %}"
                 "{% set n = state_attr('sensor.wpf7_bilanz','anzahl') | int(0) if ok else 0 %}")
    for entity, label, days in (("sensor.heizung_tages_az", "Heute", 0), ("sensor.heizung_monats_az", "Monat", 0),
                                ("sensor.wpf7_az_7_tage", "7 Tage", 7), ("sensor.wpf7_az_30_tage", "30 Tage", 30)):
        fmt = reading(entity, "", 2, "Sammelt Daten")
        if days:
            fmt = (now_valid + "{% if n >= " + str(days) + " %}" + fmt
                   + "{% else %}{{ n }} von " + str(days) + " Tagen{% endif %}")
        cards.append(mcard(entity, label, fmt, "mdi:calendar-range", "teal"))
    jaz = "sensor.heizung_jahres_az_jaz"
    year_status = (
        "{% set start = as_timestamp(today_at().replace(month=1, day=1)) %}"
        "{% set e = as_timestamp(state_attr('sensor.heizung_strom_jahr','last_reset'), 0) %}"
        "{% set q = as_timestamp(state_attr('sensor.heizung_warme_jahr','last_reset'), 0) %}"
        "{% if not e or not q %}Zählerstart unbekannt"
        "{% elif not (start <= e < start+60 and start <= q < start+60) %}Kein gemeinsamer Start am 1. Januar"
        "{% elif states('sensor.heizung_strom_jahr') | float(5) < 5 %}Warte auf 5 kWh Strom"
        "{% else %}" + reading(jaz, "", 2, "Zählerwerte fehlen") + "{% endif %}"
    )
    cards.extend([
        mcard(BALANCE, now_valid + "Gemeinsam gemessen · {{ n }} {{ 'Tag' if n == 1 else 'Tage' }}",
              now_valid + "{% if n and is_number(states('sensor.wpf7_bilanz')) %}"
              + reading(BALANCE, "", 2) + " · {{ strptime(state_attr('sensor.wpf7_bilanz','von'),'%Y-%m-%d').strftime('%d.%m.') }}"
              " – {{ strptime(state_attr('sensor.wpf7_bilanz','bis'),'%Y-%m-%d').strftime('%d.%m.') }}"
              "{% else %}Warte auf vollständige Tage{% endif %}",
              "mdi:calendar-check-outline", "teal", cols=12),
        mcard(jaz, "Jahresarbeitszahl", year_status,
              "mdi:calendar-star", "{{ 'teal' if is_number(states('sensor.heizung_jahres_az_jaz')) else 'blue-grey' }}", cols=12),
    ])
    return grid("Arbeitszahlen", "mdi:chart-line", cards)


def trace(entity, name, color, axis=None, digits=1, duration="5min", **settings):
    line = {
        "entity": entity, "name": name, "color": color, "float_precision": digits,
        "show": {"legend_value": False}, "extend_to": False, "stroke_width": 2,
    }
    if axis:
        line["yaxis_id"] = axis
    if duration == "5min" and entity != WP + "geschatzter_cop":
        # Recorder has time-weighted means even when no state changed inside
        # a bucket. Keep actual COP gaps at idle rather than joining runs.
        line["statistics"] = {"type": "mean", "period": "5minute", "align": "middle"}
    elif duration:
        line["group_by"] = {"func": "avg", "duration": duration, "fill": "null"}
    return {**line, **settings}


def trend(label, lines, period="24h", axes=None, annotations=None, **options):
    chart = {
        "type": "custom:apexcharts-card",
        "grid_options": {"columns": 12, "rows": "auto"},
        "graph_span": period, "update_interval": "2min" if period == "24h" else "15min",
        "apex_config": {
            "chart": {"height": 246, "toolbar": {"show": False}},
            "legend": {"show": True, "fontSize": "11px", "itemMargin": {"horizontal": 5}},
            "grid": {"strokeDashArray": 3},
            "noData": {"text": "Noch keine Messwerte"},
            "xaxis": {"labels": {"format": "HH:mm" if period == "24h" else "dd.MM."}},
        },
        "header": {"show": False, "show_states": False},
        "series": lines,
        **options,
    }
    if axes:
        chart["yaxis"] = axes
    if annotations:
        chart["apex_config"]["annotations"] = annotations
    return grid(label + " · " + {"24h": "24 h", "7d": "7 Tage", "30d": "30 Tage"}[period],
                "mdi:chart-line", [chart])


def trends(extra_rooms):
    # Room sensors often report the same value for longer than five minutes.
    # Plot recorded changes directly to avoid gaps between identical readings.
    indoor = [trace(LIVING, "Wohnzimmer", "#ff9b55", duration=None, extend_to="now")]
    if extra_rooms:
        indoor.extend([trace(extra_rooms[0], "Kinderzimmer", "#53beff", duration=None, extend_to="now"),
                       trace(extra_rooms[1], "Bastelzimmer", "#ba9cf8", duration=None, extend_to="now")])
    indoor.append(trace(TARGET, "Ziel", "#42d6b1", duration=None,
                        curve="stepline", extend_to="now", stroke_width=2))

    def temperatures(axis, duration):
        return [
            trace(WP + "wp_vorlauf_ist", "Vorlauf", "#ff9256", axis, duration=duration),
            trace(WP + "rucklauf_ist_temperatur", "Rücklauf", "#53beff", axis, duration=duration),
            trace(WP + "puffersolltemperatur", "Puffer-Soll", "#42d6b1", axis, duration=duration),
        ]

    def daily(field):
        return ("return (entity.attributes.tage || []).map(row => "
                "[Number(row.zeit) + 43200000, row." + field + "]);")

    return [
        trend("Raumkomfort", indoor),
        trend("Heizkreis", [
            *temperatures("temperature", "5min"),
            trace(WP + "verdichter_aktiv", "Verdichter", "#8899bb", "on", digits=0,
                  duration=None, type="area", curve="stepline", opacity=0.14,
                  stroke_width=0, extend_to="now"),
        ], axes=[{"id": "temperature", "decimals": 0},
                 {"id": "on", "min": 0, "max": 1, "show": False}]),
        trend("Hydraulik", [
            trace(WILO_FLOW, "Durchfluss (m³/h)", "#53beff", "flow", 3),
            trace(S + "wilo_forderhohe", "Förderhöhe (m)", "#42d6b1", "head", 2),
        ], axes=[{"id": "flow", "min": 0, "max": "~0.9", "decimals": 2},
                 {"id": "head", "min": 0, "max": "~4", "decimals": 1, "opposite": True}],
              annotations={"yaxis": [{
                  "y": 0.75, "yAxisIndex": 0, "borderColor": "#fbbf24", "strokeDashArray": 4,
                  "label": {"text": "0,75 unter Last", "style": {"background": "#fbbf24", "color": "#17202a"}},
              }]}),
        trend("Effizienz", [
            trace(S + "warmeleistung_live", "Wärme (kW)", "#ff9256", "power", 2),
            trace(WP + "elektrische_leistung_anzeige", "Strom (kW)", "#ffc857", "power", 2,
                  transform="return x === null || !Number.isFinite(Number(x)) ? null : Number(x) / 1000;"),
            trace(WP + "geschatzter_cop", "COP", "#42d6b1", "cop", 2),
        ], axes=[{"id": "power", "min": 0, "decimals": 1},
                 {"id": "cop", "min": 0, "max": "~4", "opposite": True, "decimals": 1}]),
        trend("Tagesbilanz", [
            trace(BALANCE, "Strom (kWh)", "#ffc857", "energy", 2, None,
                  type="column", stroke_width=0, opacity=0.6, data_generator=daily("strom")),
            trace(BALANCE, "Tages-AZ", "#42d6b1", "az", 2, None,
                  data_generator=daily("az"), curve="straight"),
        ], period="30d", span={"end": "day", "offset": "-1d"},
              axes=[{"id": "energy", "min": 0, "decimals": 0},
                    {"id": "az", "min": 0, "max": "~4", "opposite": True, "decimals": 1}]),
        trend("Heizkurve", [
            *temperatures(None, "30min"),
            trace(WP + "aussentemperatur", "Außen", "#ba9cf8", duration="30min"),
        ], period="7d"),
    ]


def settings_section(extra_rooms):
    options = [{"type": "select-options"}]
    cards = [
        tile(MODE, "Betriebsmodus", cols=12, rows=2, features=options, features_pos="bottom"),
        tile(ROOM, "Raumführung", cols=12, features=[{"type": "toggle"}], features_pos="inline"),
    ]
    if extra_rooms:
        cards.append(tile(ROOM_MODE, "Referenz", cols=12, rows=2, features=options, features_pos="bottom"))
    cards.extend([
        tile(SG, "SG Ready", cols=12, rows=2, features=options, features_pos="bottom"),
        tile(S + "heizkurve", "Heizkurve"), tile(WP + "vorlauf_solltemperatur", "Vorlauf-Soll"),
    ])
    for entity, name in ((ROOM_PENDING, "Rückstellung Raum"), (WILO_PENDING, "Rückstellung Wilo")):
        card = mcard(entity, name,
                     "{{ 'Offen' if is_state('" + entity + "','on') else 'Keine ausstehend' if is_state('"
                     + entity + "','off') else 'Status fehlt' }}", "mdi:timer-sand",
                     "{{ 'teal' if is_state('" + entity + "','off') else 'amber' }}")
        card.update(tap_action={"action": "none"}, icon_tap_action={"action": "none"})
        cards.append(card)
    return grid("Regelung & Sollwerte", "mdi:tune-variant", cards, span=3)


def operating_delta(entity, label):
    return mcard(entity, label,
                 "{% if is_number(states('" + entity + "')) %}" + reading(entity, " K")
                 + "{% elif is_state('binary_sensor.heizung_verdichter_lauft','off') and "
                 "is_state('binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_relaisdaten_aktuell','on') %}Standby"
                 "{% else %}Messung fehlt{% endif %}", "mdi:thermometer-lines", "cyan")


def build_dashboard(extra_rooms=()):
    if extra_rooms and (len(extra_rooms) != 2 or len({LIVING, *extra_rooms}) != 3
                        or not all(re.fullmatch(r"sensor\.[a-z0-9_]+", e) for e in extra_rooms)):
        raise ValueError("Specify two distinct HA temperature sensor IDs for the multi-room package")
    view_overview = {
        "title": "Übersicht",
        "path": "heizung",
        "icon": "mdi:heat-pump",
        "type": "sections",
        "max_columns": 3,
        "sections": [
            overview_header(REFERENCE if extra_rooms else LIVING),
            room_section(extra_rooms), circuit_section(), pump_section(),
            performance_section(), energy_section(), efficiency_section(),
            *trends(extra_rooms),
        ],
    }

    # =========================================================================
    # TAB 2: Wilo Pumpe (Stratos PICO Monitoring, Steuerung & Schutz)
    # =========================================================================
    view_wilo = {
        "title": "Wilo Pumpe",
        "path": "wilo",
        "icon": "mdi:pump",
        "type": "sections",
        "max_columns": 3,
        "sections": [
            # --- Section 1: Live-Messwerte ---
            {
                "type": "grid",
                "cards": [
                    heading("Live-Messwerte", "mdi:gauge"),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_volumenstrom", "Volumenstrom", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_forderhohe", "Förderhöhe", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_elektrische_leistung", "Leistung", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_drehzahl", "Drehzahl", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_wassertemperatur", "Wassertemperatur", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_regelungsart", "Regelungsart", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_sollwert", "Sollwert (m)", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_sollwert_prozent", "Sollwert (%)", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_betriebsstunden", "Betriebsstunden", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_elektrische_energie", "Energie gesamt", cols=6),
                    tile("sensor.wilo_strom_tag", "Strom heute", cols=6),
                    tile("sensor.wilo_strom_monat", "Strom Monat", cols=6),
                    flow_history(),
                ],
            },
            # --- Section 2: Direktsteuerung (Wilo BT) ---
            {
                "type": "grid",
                "cards": [
                    heading("Direktsteuerung (Wilo BT)", "mdi:tune"),
                    tile(
                        "switch.utility_room_stiebel_eltron_wpf_7_wilo_pumpe_betrieb",
                        "Pumpe Betrieb",
                        cols=12,
                        features=[{"type": "toggle"}],
                        features_pos="inline",
                    ),
                    tile(
                        "number.utility_room_stiebel_eltron_wpf_7_wilo_sollwert_forderhohe",
                        "Sollwert Förderhöhe",
                        cols=12,
                        rows=2,
                        features=[{"type": "numeric-input", "style": "buttons"}],
                        features_pos="bottom",
                    ),
                    tile(
                        "number.utility_room_stiebel_eltron_wpf_7_wilo_sollwert_prozent_steuerung",
                        "Sollwert Prozent",
                        cols=12,
                        rows=2,
                        features=[{"type": "numeric-input", "style": "slider"}],
                        features_pos="bottom",
                    ),
                    tile(
                        "select.utility_room_stiebel_eltron_wpf_7_wilo_regelungsart_auswahl",
                        "Regelungsart Auswahl",
                        cols=12,
                        rows=2,
                        features=[{"type": "select-options"}],
                        features_pos="bottom",
                    ),
                    tile(
                        "switch.utility_room_stiebel_eltron_wpf_7_wilo_nachtabsenkung",
                        "Nachtabsenkung",
                        cols=6,
                        features=[{"type": "toggle"}],
                        features_pos="inline",
                    ),
                    tile(
                        "switch.utility_room_stiebel_eltron_wpf_7_wilo_druckunabhangiges_ventil",
                        "Druckunabh. Ventil",
                        cols=6,
                        features=[{"type": "toggle"}],
                        features_pos="inline",
                    ),
                    tile(
                        "switch.utility_room_stiebel_eltron_wpf_7_wilo_entluftung",
                        "Entlüftung starten",
                        cols=6,
                        features=[{"type": "toggle"}],
                        features_pos="inline",
                    ),
                    tile("binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_entluftung_aktiv", "Entlüftung aktiv", cols=6),
                ],
            },
            # --- Section 3: Automatik & WPF-7-Schutz ---
            {
                "type": "grid",
                "cards": [
                    heading("Automatik & WPF-7-Schutz", "mdi:shield-check"),
                    tile(
                        "input_boolean.wpf7_wilo_mindestdurchfluss_schutz",
                        "Mindestdurchfluss-Schutz",
                        cols=12,
                        features=[{"type": "toggle"}],
                        features_pos="inline",
                    ),
                    tile(WILO_LOW, "Durchfluss-Alarm (< 0,75 m³/h)", cols=12),
                    note(WILO_LOW, "Aktiver Durchflussalarm", capacity_hint(),
                         [visible(WILO_LOW)], "mdi:waves-arrow-down", "red"),
                    mcard(FLOW_RESERVE, "Reserve unter Last", reading(FLOW_RESERVE, " m³/h", 3,
                          "Keine aktuelle Lastmessung"), "mdi:waves-arrow-right",
                          "{{ 'amber' if states('sensor.wpf7_durchflussreserve') | float(0) < 0 else 'blue-grey' }}", cols=12),
                    tile(
                        "input_boolean.wpf7_wilo_standby_absenkung",
                        "Standby-Absenkung",
                        cols=12,
                        features=[{"type": "toggle"}],
                        features_pos="inline",
                    ),
                    tile(
                        "input_number.wpf7_wilo_sollwert_betrieb",
                        "Sollwert Betrieb",
                        cols=6,
                        rows=2,
                        features=[{"type": "numeric-input", "style": "buttons"}],
                        features_pos="bottom",
                    ),
                    tile(
                        "input_number.wpf7_wilo_sollwert_standby",
                        "Sollwert Standby",
                        cols=6,
                        rows=2,
                        features=[{"type": "numeric-input", "style": "buttons"}],
                        features_pos="bottom",
                    ),
                    tile(
                        "input_number.wpf7_wilo_nachlauf_min",
                        "Nachlaufzeit",
                        cols=12,
                        rows=2,
                        features=[{"type": "numeric-input", "style": "buttons"}],
                        features_pos="bottom",
                    ),
                    {
                        "type": "markdown",
                        "content": (
                            "**Automatische Förderhöhe**\n"
                            "- **Durchfluss** unter 0,75 m³/h für 15 s bei laufender WP löst eine Warnung aus. Mit aktivem Schutz und aktuellen Werten fordert HA in Druckregelung +0,5 m an, bis maximal 3,5 m.\n"
                            "- **Standby-Absenkung** reagiert auf erkannten Bedarf. Ein fester Vorlauf zum Verdichterstart ist nicht garantiert. Der Nachlauf beginnt bei bestätigtem Leerlauf."
                        ),
                        "grid_options": {"columns": 12},
                    },
                ],
            },
            # --- Section 4: Wilo Verlauf 24h (2 cols) ---
            {
                "type": "grid",
                "column_span": 2,
                "cards": [
                    heading("Pumpenverlauf (24h)", "mdi:chart-areaspline"),
                    {
                        "type": "custom:apexcharts-card",
                        "grid_options": {"columns": "full", "rows": "auto"},
                        "header": {
                            "show": True,
                            "title": "Volumenstrom, Förderhöhe & Leistung",
                            "show_states": True,
                            "colorize_states": True,
                        },
                        "graph_span": "24h",
                        "update_interval": "2min",
                        "apex_config": {"chart": {"height": 320}, "stroke": {"width": 2, "curve": "smooth"}},
                        "yaxis": [
                            {"id": "flow", "min": 0, "max": "~2.0", "decimals": 2, "apex_config": {"title": {"text": "m³/h"}}},
                            {"id": "head", "min": 0, "max": "~5.0", "decimals": 1, "opposite": True, "apex_config": {"title": {"text": "m"}}},
                            {"id": "watt", "min": 0, "max": "~45", "decimals": 0, "show": False},
                        ],
                        "series": [
                            {
                                "entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_volumenstrom",
                                "name": "Volumenstrom",
                                "color": "#2980b9",
                                "yaxis_id": "flow",
                                "float_precision": 2,
                                "group_by": {"func": "avg", "duration": "5min"},
                            },
                            {
                                "entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_forderhohe",
                                "name": "Förderhöhe",
                                "color": "#16a085",
                                "yaxis_id": "head",
                                "float_precision": 2,
                                "group_by": {"func": "avg", "duration": "5min"},
                            },
                            {
                                "entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_elektrische_leistung",
                                "name": "Leistung (W)",
                                "color": "#f39c12",
                                "yaxis_id": "watt",
                                "float_precision": 1,
                                "group_by": {"func": "avg", "duration": "5min"},
                            },
                        ],
                    },
                ],
            },
            # --- Section 5: BLE & Gerätedaten (1 col) ---
            {
                "type": "grid",
                "cards": [
                    heading("BLE & Gerätedaten", "mdi:bluetooth"),
                    {
                        "type": "entities",
                        "show_header_toggle": False,
                        "state_color": True,
                        "grid_options": {"columns": 12},
                        "entities": [
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_verbunden", "name": "Verbunden"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_authentifiziert", "name": "Authentifiziert"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_protokollstatus", "name": "Protokollstatus"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_storung", "name": "Störung"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wilo_warnung", "name": "Warnung"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_aktive_meldungen", "name": "Aktive Meldungen"},
                            {"type": "divider"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_geratename", "name": "Gerätename"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_pumpentyp", "name": "Pumpentyp"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_seriennummer", "name": "Seriennummer"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_softwareversion", "name": "Softwareversion"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_max_forderhohe", "name": "Max. Förderhöhe"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_wilo_max_volumenstrom", "name": "Max. Volumenstrom"},
                            {"type": "divider"},
                            {"entity": "switch.utility_room_stiebel_eltron_wpf_7_wilo_ble_verbindung", "name": "BLE Verbindung"},
                            {"entity": "button.utility_room_stiebel_eltron_wpf_7_wilo_authentifizieren", "name": "Neu authentifizieren"},
                        ],
                    },
                ],
            },
        ],
    }

    # =========================================================================
    # TAB 3: Diagnose & Wartung (Kältekreis R410A, Relais, CAN, ESP32)
    # =========================================================================
    view_diag = {
        "title": "Diagnose & Wartung",
        "path": "diagnose",
        "icon": "mdi:wrench-cog",
        "type": "sections",
        "max_columns": 3,
        "sections": [
            settings_section(extra_rooms),
            # --- Section 1: Kältekreis (R410A) ---
            {
                "type": "grid",
                "cards": [
                    heading("Kältekreis (R410A)", "mdi:snowflake-thermometer"),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_hochdruck_kaltekreis", "Hochdruck (HD)", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_kondensationstemperatur_r410a", "Kondensationstemp.", cols=6),
                    operating_delta(S + "verflussiger_gradigkeit", "Grädigkeit"),
                    operating_delta(S + "heissgas_uberhitzung", "Überhitzung"),
                    tile("sensor.stiebel_eltron_wpf_7_heissgas_temperatur", "Heißgas", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_quellen_isttemperatur_sole", "Sole Ist", cols=6),
                    tile("sensor.stiebel_eltron_wpf_7_quellen_solltemperatur_sole", "Sole Soll (Min)", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_cop_volumenstrom_quelle", "COP Flow-Quelle", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wp_leistung_ohne_wilo", "WP ohne Wilo", cols=6),
                    tile("sensor.utility_room_stiebel_eltron_wpf_7_wilo_leistungsanteil", "Wilo Anteil", cols=6),
                ],
            },
            # --- Section 2: WPM i Relais & Betriebsstunden ---
            {
                "type": "grid",
                "cards": [
                    heading("WPM i Relais & Zähler", "mdi:electric-switch"),
                    standstill(cols=12),
                    {
                        "type": "entities",
                        "show_header_toggle": False,
                        "state_color": True,
                        "grid_options": {"columns": 12},
                        "entities": [
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_relaisdaten_aktuell", "name": "Relaisdaten aktuell"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_storungsdaten_aktuell", "name": "Störungsdaten aktuell"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_reglerdaten_aktuell", "name": "Reglerdaten aktuell"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_brennerdaten_aktuell", "name": "Brennerdaten aktuell"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_verdichter_relais", "name": "Verdichter (Bit 2+3)"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_quellenpumpe", "name": "Quellenpumpe (Bit 8)"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_pufferladepumpe", "name": "Pufferladepumpe (Bit 6)"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_heizkreispumpe", "name": "Heizkreispumpe (Bit 5)"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_heizstab_stufe_1_dhc1", "name": "Heizstab DHC1 (Bit 0)"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_wp_heizstab_stufe_2_dhc2", "name": "Heizstab DHC2 (Bit 1)"},
                            {"type": "divider"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_verdichter_betriebsstunden", "name": "Verdichter gesamt"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_heizstab_stufe_1_betriebsstunden", "name": "Heizstab Stufe 1 gesamt"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_heizstab_stufe_2_betriebsstunden", "name": "Heizstab Stufe 2 gesamt"},
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_sommerbetrieb", "name": "Sommerbetrieb-Automatik (18 °C)"},
                            {"type": "divider"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_fehlerstatus_klartext", "name": "Fehlerstatus"},
                            {"entity": "sensor.stiebel_eltron_wpf_7_fehler_code", "name": "Fehler-Code"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_relaisstatus_bits", "name": "Relais-Bits (0x0a20)"},
                        ],
                    },
                ],
            },
            # --- Section 3: Bus & ESP32 ---
            {
                "type": "grid",
                "cards": [
                    heading("CAN-Bus & ESP32", "mdi:lan"),
                    {
                        "type": "entities",
                        "show_header_toggle": False,
                        "state_color": True,
                        "grid_options": {"columns": 12},
                        "entities": [
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_can_state", "name": "CAN-Zustand"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_can_bus_errors", "name": "Busfehler"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_can_tx_error_counter", "name": "TX-Fehler"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_can_rx_error_counter", "name": "RX-Fehler"},
                            {"type": "divider"},
                            {"entity": "sensor.stiebel_eltron_wpf_7_wifi_signal_dbm_2", "name": "WLAN"},
                            {"entity": "sensor.stiebel_eltron_wpf_7_firmware_version", "name": "Firmware"},
                            {"entity": "sensor.stiebel_eltron_wpf_7_esphome_version", "name": "ESPHome"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_uptime", "name": "Uptime"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_reset_grund", "name": "Reset-Grund"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_heap_frei", "name": "Heap frei"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_heap_grosster_block", "name": "Heap größter Block"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_psram_frei", "name": "PSRAM frei"},
                        ],
                    },
                ],
            },
            # --- Section 4: Kältekreis-Verlauf (24h, full 3 cols) ---
            {
                "type": "grid",
                "column_span": 3,
                "cards": [
                    heading("Kältekreis- & Leistungsverlauf (24h)", "mdi:chart-line"),
                    {
                        "type": "custom:apexcharts-card",
                        "grid_options": {"columns": "full", "rows": "auto"},
                        "header": {
                            "show": True,
                            "title": "Hochdruck (bar), Heißgas, Vorlauf & Sole",
                            "show_states": True,
                            "colorize_states": True,
                        },
                        "graph_span": "24h",
                        "update_interval": "5min",
                        "apex_config": {"chart": {"height": 320}, "stroke": {"width": 2}},
                        "yaxis": [
                            {"id": "temp", "min": 0, "max": "~70", "decimals": 0, "apex_config": {"title": {"text": "°C"}}},
                            {"id": "bar", "min": 5, "max": "~35", "decimals": 0, "opposite": True, "apex_config": {"title": {"text": "bar"}}},
                        ],
                        "series": [
                            {
                                "entity": "sensor.utility_room_stiebel_eltron_wpf_7_hochdruck_kaltekreis",
                                "name": "Hochdruck (bar)",
                                "color": "#9b59b6",
                                "yaxis_id": "bar",
                                "float_precision": 1,
                                "group_by": {"func": "avg", "duration": "5min"},
                            },
                            {
                                "entity": "sensor.stiebel_eltron_wpf_7_heissgas_temperatur",
                                "name": "Heißgas",
                                "color": "#e74c3c",
                                "yaxis_id": "temp",
                                "float_precision": 1,
                                "group_by": {"func": "avg", "duration": "5min"},
                            },
                            {
                                "entity": "sensor.utility_room_stiebel_eltron_wpf_7_kondensationstemperatur_r410a",
                                "name": "Kondensation (R410A)",
                                "color": "#e67e22",
                                "yaxis_id": "temp",
                                "float_precision": 1,
                                "group_by": {"func": "avg", "duration": "5min"},
                            },
                            {
                                "entity": "sensor.stiebel_eltron_wpf_7_wp_vorlauf_ist",
                                "name": "WP Vorlauf",
                                "color": "#f1c40f",
                                "yaxis_id": "temp",
                                "float_precision": 1,
                                "group_by": {"func": "avg", "duration": "5min"},
                            },
                            {
                                "entity": "sensor.utility_room_stiebel_eltron_wpf_7_quellen_isttemperatur_sole",
                                "name": "Sole Ist",
                                "color": "#3498db",
                                "yaxis_id": "temp",
                                "float_precision": 1,
                                "group_by": {"func": "avg", "duration": "5min"},
                            },
                        ],
                    },
                ],
            },
            # --- Section 5: Wartung & WPM i Zeit / Raum-Soll ---
            {
                "type": "grid",
                "cards": [
                    heading("Wartung & WPM i", "mdi:wrench"),
                    {
                        "type": "entities",
                        "show_header_toggle": False,
                        "state_color": True,
                        "grid_options": {"columns": 12},
                        "entities": [
                            {"entity": "sensor.stiebel_eltron_wpf_7_datum", "name": "WPM i Datum"},
                            {"entity": "sensor.stiebel_eltron_wpf_7_uhrzeit", "name": "WPM i Uhrzeit"},
                            {"entity": "button.stiebel_eltron_wpf_7_update_uhrzeit", "name": "Uhrzeit senden"},
                            {"entity": "button.stiebel_eltron_wpf_7_update_datum", "name": "Datum senden"},
                            {"type": "section", "label": "Sollwerte & SG Ready"},
                            {"entity": "number.stiebel_eltron_wpf_7_raum_solltemperatur_ii", "name": "Raum-Soll II"},
                            {"entity": "number.stiebel_eltron_wpf_7_raum_solltemperatur_iii", "name": "Raum-Soll III"},
                            {"entity": "number.utility_room_stiebel_eltron_wpf_7_sg_ready_boost_zustand_3", "name": "SG Ready Boost 3"},
                            {"entity": "number.utility_room_stiebel_eltron_wpf_7_sg_ready_boost_zustand_4", "name": "SG Ready Boost 4"},
                            {"type": "section", "label": "CAN-Brücke"},
                            {
                                "type": "button",
                                "name": "CAN-Brücke neu starten",
                                "icon": "mdi:restart",
                                "action_name": "Neustart",
                                "tap_action": {
                                    "action": "perform-action",
                                    "perform_action": "button.press",
                                    "target": {"entity_id": "button.stiebel_eltron_wpf_7_restart"},
                                    "confirmation": {
                                        "text": "CAN-Brücke (ESP32) wirklich neu starten? Die Wärmepumpe läuft weiter."
                                    },
                                },
                            },
                        ],
                    },
                ],
            },
            # --- Section 6: Automationen & Rohwerte ---
            {
                "type": "grid",
                "column_span": 2,
                "cards": [
                    heading("Automationen & Roh-Diagnose", "mdi:robot"),
                    {
                        "type": "entities",
                        "show_header_toggle": False,
                        "state_color": True,
                        "grid_options": {"columns": 12},
                        "entities": [
                            {"entity": "binary_sensor.utility_room_stiebel_eltron_wpf_7_sg_ready_eingriff_aktiv", "name": "SG Ready Eingriff aktiv"},
                            {"entity": "sensor.wpf7_gesamtanforderung", "name": "Gesamtanforderung"},
                            {"entity": "binary_sensor.wpf7_wilo_bereit", "name": "Förderhöhe steuerbar"},
                            {"entity": "automation.wpf_7_wilo_mindestdurchfluss_schutz", "name": "Automation: Mindestdurchfluss-Schutz"},
                            {"entity": "automation.wpf_7_wilo_standby_absenkung", "name": "Automation: Wilo Standby-Absenkung"},
                            {"entity": "automation.wpf_7_storungs_heizstab_alarm", "name": "Automation: Störungs- & Heizstab-Alarm"},
                            {"type": "divider"},
                            {"entity": "binary_sensor.stiebel_eltron_wpf_7_brenner", "name": "Signal BRENNER (0x601)"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_maschinendruck_roh", "name": "Maschinendruck (roh, 0x0268)"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_relaisstatus_roh", "name": "Relaisstatus (roh, 0x0a20)"},
                            {"entity": "sensor.utility_room_stiebel_eltron_wpf_7_zweiter_we_status_roh", "name": "WP_EVU / 2. WE (roh, 0xfdab)"},
                            {"entity": "switch.utility_room_stiebel_eltron_wpf_7_can_busmonitor_nur_lesen", "name": "CAN-Busmonitor (nur lesen)"},
                        ],
                    },
                ],
            },
        ],
    }

    return {"views": [view_overview, view_wilo, view_diag]}

def collect_entities(obj, found=None):
    if found is None:
        found = set()
    if isinstance(obj, dict):
        for k, v in obj.items():
            if k in ("entity", "entity_id") and isinstance(v, str) and "." in v:
                found.add(v)
            else:
                collect_entities(v, found)
    elif isinstance(obj, list):
        for item in obj:
            collect_entities(item, found)
    elif isinstance(obj, str):
        for m in re.findall(r"(?:states|is_state|state_attr|has_value)\('([a-z_]+\.[a-z0-9_]+)'", obj):
            found.add(m)
    return found

if __name__ == "__main__":
    import argparse
    from pathlib import Path

    parser = argparse.ArgumentParser(description="Build the WPF 7 + Wilo Stratos PICO Home Assistant dashboard JSON.")
    parser.add_argument(
        "-o", "--output",
        type=Path,
        default=Path(__file__).resolve().parent / "dashboard_heatingpump.json",
        help="Output JSON path (default: dashboard_heatingpump.json next to this script)",
    )
    parser.add_argument(
        "--validate",
        action="store_true",
        help="Validate all entity IDs against a live Home Assistant instance via HASS_URL and HASS_TOKEN",
    )
    parser.add_argument(
        "--extra-rooms", nargs=2, metavar=("KINDERZIMMER", "BASTELZIMMER"), default=(),
        help="For multi-room installations with a mode selector and reference temperature, add these two entity IDs",
    )
    args = parser.parse_args()

    cfg = build_dashboard(extra_rooms=args.extra_rooms)
    args.output.write_text(json.dumps(cfg, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    refs = collect_entities(cfg)
    print(f"Built dashboard: {len(cfg['views'])} views, {len(refs)} unique entity refs -> {args.output}")

    if args.validate:
        base, token = load_ha_env()
        req = urllib.request.Request(base + "/api/states", headers={"Authorization": "Bearer " + token})
        live_ids = {s["entity_id"] for s in json.loads(urllib.request.urlopen(req, timeout=15).read().decode())}
        missing = sorted(refs - live_ids)
        print(f"Live validation: {len(missing)} missing entities")
        if missing:
            print("MISSING ENTITIES:", missing)
            raise SystemExit(1)
        print("ALL ENTITY REFERENCES VERIFIED 100% AGAINST LIVE HOME ASSISTANT!")
