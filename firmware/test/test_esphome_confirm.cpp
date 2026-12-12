// Confirm and retry in the ESPHome component (hisense_map.h): did a command take, should it be sent
// again, and is a difference between what was asked and what the unit reports just the unit being
// itself. Plus power and mode in one frame.
//
// The first half checks each decision on its own. The second half runs the hub's command tracker
// (CommandTracker in hisense_commands.h, the class HisenseAC itself uses) against a model of the
// unit that can lose frames, swallow special-mode commands inside its debounce, pin its setpoint
// and force turbo. `Rig` below is only the clock, the frame sink and what an entity would show.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "hisense_commands.h"
#include "hisense_map.h"
#include "hisense_protocol.h"

namespace H = esphome::hisense_ac;

static int g_fail = 0;
static int g_checks = 0;
#define CHECK(cond, ...) \
  do { \
    g_checks++; \
    if (!(cond)) { \
      g_fail++; \
      printf("  FAIL %s:%d ", __FILE__, __LINE__); \
      printf(__VA_ARGS__); \
      printf("\n"); \
    } \
  } while (0)

static const H::SpecialState NO_SPECIAL{};

static H::UnitView view(bool on, H::Mode mode, int setpoint, uint8_t fan_raw) {
  H::UnitView v;
  v.power_on = on;
  v.mode_valid = true;
  v.mode = mode;
  v.setpoint_c = (int8_t) setpoint;
  v.fan_raw = fan_raw;
  return v;
}

// ---- Transport: a frame with no reply -----------------------------------------------------------
static void test_resend_rule() {
  printf("-- a command frame with no reply\n");
  CHECK(H::command_resend_allowed(1, true) && H::command_resend_allowed(2, true), "sent again after one and two");
  CHECK(!H::command_resend_allowed(3, true), "three sends is the limit");
  for (int sends = 0; sends < 8; sends++)
    CHECK(!H::command_resend_allowed((uint8_t) sends, false), "never into a unit that is not answering (%d)", sends);
}

static void test_reply_verdict() {
  printf("-- what the reply to a command says\n");
  uint8_t tx[H::CMD_FRAME_MAX];
  size_t n = H::build_command(H::AcCommand{}, tx, sizeof(tx));
  uint8_t reply[20] = {0xF4, 0xF5, 0x01, 0x40, 0x0B};
  reply[13] = 0x65;
  reply[15] = 0x01;
  CHECK(H::command_reply_verdict(tx, n, nullptr, 0) == H::COMMAND_REPLY_NONE, "no frame");
  CHECK(H::command_reply_verdict(tx, n, reply, 0) == H::COMMAND_REPLY_NONE, "empty window");
  CHECK(H::command_reply_verdict(tx, n, reply, sizeof(reply)) == H::COMMAND_REPLY_ACK, "echo with ack 1");
  reply[15] = 0x00;
  CHECK(H::command_reply_verdict(tx, n, reply, sizeof(reply)) == H::COMMAND_REPLY_NAK, "echo without the ack");
  reply[15] = 0x01;
  reply[14] = 0x40;
  CHECK(H::command_reply_verdict(tx, n, reply, sizeof(reply)) == H::COMMAND_REPLY_OTHER, "sub-class differs");
  reply[14] = 0x00;
  reply[13] = 0x66;
  CHECK(H::command_reply_verdict(tx, n, reply, sizeof(reply)) == H::COMMAND_REPLY_OTHER, "a status frame");
  reply[13] = 0x1E;
  CHECK(H::command_reply_verdict(tx, n, reply, sizeof(reply)) == H::COMMAND_REPLY_OTHER, "a link frame");
  reply[13] = 0x65;
  CHECK(H::command_reply_verdict(tx, n, reply, 15) == H::COMMAND_REPLY_OTHER, "too short to hold the ack byte");
}

// ---- Power and mode in one frame ----------------------------------------------------------------
static void test_one_frame_power() {
  printf("-- power and mode in one frame\n");
  uint8_t on[H::CMD_FRAME_MAX];
  CHECK(H::build_power_frame(true, on, sizeof(on)) > 0 && on[H::CMD_MODE_BYTE] == H::CMD_POWER_ON_BITS,
        "the power-on bits are the literal power-on frame's byte 18 (0x%02X)", on[H::CMD_MODE_BYTE]);
  // Byte 18 as the stock module sends it: 0x5C cool and 0x3C heat are in the stock image (RE docs/10
  // section 5b-2). The other three follow from the same field rule and still need a unit.
  const struct {
    H::Mode mode;
    uint8_t byte18;
  } rows[] = {
      {H::MODE_COOL, 0x5C}, {H::MODE_HEAT, 0x3C}, {H::MODE_AUTO, 0x9C}, {H::MODE_DRY, 0x7C}, {H::MODE_FAN, 0x1C}};
  for (const auto &row : rows) {
    H::AcCommand c;
    c.mode = row.mode;
    uint8_t plain[H::CMD_FRAME_MAX], with[H::CMD_FRAME_MAX];
    size_t np = H::build_command(c, plain, sizeof(plain));
    c.power_on = true;
    size_t nw = H::build_command(c, with, sizeof(with));
    CHECK(nw > 0 && with[18] == row.byte18, "mode %d with power-on is 0x%02X (got 0x%02X)", (int) row.mode, row.byte18,
          with[18]);
    CHECK(np > 0 && plain[18] == (row.byte18 & 0xF0), "and without it the run bits stay clear (0x%02X)", plain[18]);
    CHECK(H::status_checksum_ok(with, nw) || nw > H::CMD_FRAME_LEN, "checksum covers the new bits");
    int diff = 0;
    for (size_t i = 0; i < H::CMD_CHK_OFFSET; i++)
      diff += plain[i] != with[i];
    CHECK(diff == 1, "nothing else in the frame moves (%d bytes differ)", diff);
  }
}

// ---- What a command asks ------------------------------------------------------------------------
static void test_intent() {
  printf("-- what a command asks of the unit\n");
  H::AcCommand c;
  c.mode = H::MODE_HEAT;
  c.setpoint = 22;
  c.fan = H::FAN_SPEED_MID;
  c.vswing = H::SWING_MODE_SWING;
  H::CommandIntent i = H::intent_from_command(c, H::CONFIRM_MODE | H::CONFIRM_SETPOINT);
  CHECK(i.fields == (H::CONFIRM_MODE | H::CONFIRM_SETPOINT), "only what the user asked is checked");
  CHECK(i.want.mode == H::MODE_HEAT && i.want.setpoint_c == 22 && i.want.fan_raw == 0x0E && i.want.vswing,
        "the values are the whole shadow");
  CHECK((i.known & H::CONFIRM_FAN) != 0 && (i.known & H::CONFIRM_POWER) == 0, "known: fan yes, power no");

  i = H::intent_from_command(c, H::CONFIRM_MODE | H::CONFIRM_POWER);
  CHECK((i.fields & H::CONFIRM_POWER) != 0 && i.want.power_on, "a power-on frame asks for power");

  // Every fan the entity can command has a status value to check against.
  for (uint8_t idx = 0; idx <= H::FAN_INDEX_MAX; idx++) {
    if (idx == 1)
      continue;  // quiet is the mute flag, not a fan command
    c.fan = H::fan_index_to_hisense(idx);
    i = H::intent_from_command(c, H::CONFIRM_FAN);
    CHECK(i.fields == H::CONFIRM_FAN && H::fan_raw_to_index(i.want.fan_raw) == idx, "fan index %u checks as raw 0x%02X",
          idx, i.want.fan_raw);
  }
  c.fan = H::FAN_SPEED_NOCHANGE;
  CHECK(H::intent_from_command(c, H::CONFIRM_FAN).fields == 0, "a fan the shadow does not know is not checked");
  c.fan = H::FAN_SPEED_QUIET;
  CHECK(H::intent_from_command(c, H::CONFIRM_FAN).fields == 0, "nor the quiet step");

  // An F panel reports the setpoint through f_to_c: the intent holds what will come back.
  for (int t = H::SETPOINT_MIN_C; t <= H::SETPOINT_MAX_C; t++) {
    H::AcCommand f;
    H::setpoint_to_cmd(t, true, &f);
    i = H::intent_from_command(f, H::CONFIRM_SETPOINT);
    CHECK(i.want.setpoint_c == H::f_to_c(f.setpoint), "F panel, %d C: checked as the status will read", t);
    H::AcCommand back;
    H::intent_to_command(i, true, &back);
    CHECK(back.setpoint == f.setpoint && back.fahrenheit, "and re-sent as the same wire byte (%d)", back.setpoint);
  }

  H::CommandIntent off = H::intent_power_off();
  CHECK(off.fields == H::CONFIRM_POWER && !off.want.power_on, "power off asks for exactly that");

  // Special-mode writes: one flag each.
  i = H::intent_from_special({H::SPECIAL_OP_FEATURE, H::FEATURE_ECO});
  CHECK(i.fields == H::CONFIRM_ECO && i.want.special.eco, "eco on");
  i = H::intent_from_special({H::SPECIAL_OP_FEATURE, H::FEATURE_ECO_OFF});
  CHECK(i.fields == H::CONFIRM_ECO && !i.want.special.eco, "eco off");
  i = H::intent_from_special({H::SPECIAL_OP_FEATURE, H::FEATURE_TURBO});
  CHECK(i.fields == H::CONFIRM_TURBO && i.want.special.turbo, "turbo on");
  i = H::intent_from_special({H::SPECIAL_OP_FEATURE, H::FEATURE_NONE});
  CHECK(i.fields == H::CONFIRM_TURBO && !i.want.special.turbo, "turbo off");
  i = H::intent_from_special({H::SPECIAL_OP_MUTE, 1});
  CHECK(i.fields == H::CONFIRM_MUTE && i.want.special.mute, "quiet on");
  i = H::intent_from_special({H::SPECIAL_OP_SLEEP, 3});
  CHECK(i.fields == H::CONFIRM_SLEEP && i.want.special.sleep == 3, "sleep profile");

  // Putting an intent back into the shadow touches only its own fields.
  H::AcCommand shadow;
  shadow.mode = H::MODE_COOL;
  shadow.setpoint = 30;
  shadow.fan = H::FAN_SPEED_HIGH;
  c = H::AcCommand{};
  c.mode = H::MODE_DRY;
  c.setpoint = 18;
  c.fan = H::FAN_SPEED_LOW;
  H::intent_to_command(H::intent_from_command(c, H::CONFIRM_MODE), false, &shadow);
  CHECK(shadow.mode == H::MODE_DRY && shadow.setpoint == 30 && shadow.fan == H::FAN_SPEED_HIGH, "mode only");
  H::intent_to_command(H::intent_from_command(c, H::CONFIRM_FAN | H::CONFIRM_SETPOINT), false, &shadow);
  CHECK(shadow.setpoint == 18 && shadow.fan == H::FAN_SPEED_LOW, "then setpoint and fan");
}

// ---- The unit being itself ----------------------------------------------------------------------
static void test_expected_fields() {
  printf("-- what the unit is expected to show, and what it overrides by design\n");
  const uint16_t all = H::CONFIRM_POWER | H::CONFIRM_MODE | H::CONFIRM_SETPOINT | H::CONFIRM_FAN | H::CONFIRM_SWING;
  H::AcCommand c;
  H::CommandIntent i = H::intent_from_command(c, all);

  H::UnitView v = view(true, H::MODE_COOL, 24, 0x01);
  CHECK(H::intent_expected_fields(i, v, NO_SPECIAL) == all, "cool: everything");
  v.mode = H::MODE_HEAT;
  CHECK(H::intent_expected_fields(i, v, NO_SPECIAL) == all, "heat: everything");

  for (H::Mode m : {H::MODE_AUTO, H::MODE_DRY, H::MODE_FAN}) {
    v.mode = m;
    uint16_t f = H::intent_expected_fields(i, v, NO_SPECIAL);
    CHECK((f & H::CONFIRM_SETPOINT) == 0, "mode %d: the unit keeps its own setpoint", (int) m);
    CHECK((f & H::CONFIRM_MODE) != 0 && (f & H::CONFIRM_SWING) != 0, "mode %d: mode and swing still checked", (int) m);
    CHECK(((f & H::CONFIRM_FAN) != 0) == (m != H::MODE_DRY), "mode %d: fan checked unless dry", (int) m);
  }

  v = view(false, H::MODE_COOL, 24, 0x01);
  CHECK(H::intent_expected_fields(i, v, NO_SPECIAL) == H::CONFIRM_POWER, "powered down: only power");
  H::CommandIntent no_power = H::intent_from_command(c, H::CONFIRM_SETPOINT | H::CONFIRM_FAN);
  CHECK(H::intent_expected_fields(no_power, v, NO_SPECIAL) == 0, "a setpoint sent to a unit that is off: nothing");

  v = view(true, H::MODE_COOL, 16, 0x12);
  v.special.turbo = true;
  uint16_t f = H::intent_expected_fields(i, v, NO_SPECIAL);
  CHECK(f == (H::CONFIRM_POWER | H::CONFIRM_SWING), "turbo: mode, setpoint and fan are the unit's (0x%03X)", f);
  v = view(true, H::MODE_HEAT, 24, 0x0A);
  H::SpecialState turbo_coming;
  turbo_coming.turbo = true;
  f = H::intent_expected_fields(i, v, turbo_coming);
  CHECK(f == (H::CONFIRM_POWER | H::CONFIRM_SWING), "turbo queued and not yet on: the same");

  v = view(true, H::MODE_COOL, 24, 0x02);
  v.special.mute = true;
  f = H::intent_expected_fields(i, v, NO_SPECIAL);
  CHECK((f & H::CONFIRM_FAN) == 0 && (f & H::CONFIRM_SETPOINT) != 0, "quiet pins the fan, not the setpoint");
  v.special.mute = false;
  v.special.sleep = 2;
  CHECK((H::intent_expected_fields(i, v, NO_SPECIAL) & H::CONFIRM_FAN) == 0, "a sleep profile pins the fan");
  v.special.sleep = 0;
  v.special.eco = true;
  CHECK(H::intent_expected_fields(i, v, NO_SPECIAL) == all, "eco pins nothing");

  v = view(true, H::MODE_COOL, 24, 0x01);
  v.mode_valid = false;
  f = H::intent_expected_fields(i, v, NO_SPECIAL);
  CHECK((f & (H::CONFIRM_MODE | H::CONFIRM_SETPOINT | H::CONFIRM_FAN)) == 0,
        "a status with no mode judges none of them");

  // The status view: the same remap the entity uses.
  H::AcState st;
  st.power_on = true;
  st.mode = (H::Mode) 7;
  CHECK(!H::unit_view_from_status(st).mode_valid, "status mode 7 is no mode");
  st.mode = H::MODE_AUTO;
  st.sleep_raw = 6;
  st.mute_on = true;
  H::UnitView sv = H::unit_view_from_status(st);
  CHECK(sv.mode_valid && sv.mode == H::MODE_AUTO && sv.special.sleep == 3 && sv.special.mute, "view from a status");
}

// ---- The verdict --------------------------------------------------------------------------------
static H::PendingCommand pending(const H::CommandIntent &i, const H::UnitView &before, uint32_t now) {
  H::PendingCommand p;
  H::pending_begin(&p, i, before, now);
  return p;
}

static void test_decision() {
  printf("-- did it take: wait, done, send again, give up, yield\n");
  H::AcCommand c;
  c.mode = H::MODE_HEAT;
  c.setpoint = 22;
  const H::UnitView before = view(true, H::MODE_COOL, 24, 0x01);
  const H::UnitView after = view(true, H::MODE_HEAT, 22, 0x01);
  H::PendingCommand p = pending(H::intent_from_command(c, H::CONFIRM_MODE | H::CONFIRM_SETPOINT), before, 1000);
  uint16_t unmet = 0xFFFF;

  CHECK(H::confirm_decision(H::PendingCommand{}, before, NO_SPECIAL, 0, 2, &unmet) == H::CONFIRM_DONE && unmet == 0,
        "nothing waiting");
  CHECK(H::confirm_decision(p, before, NO_SPECIAL, 1000 + H::CONFIRM_SETTLE_MS - 1, 2, &unmet) == H::CONFIRM_WAIT,
        "inside the settle time a stale status proves nothing");
  CHECK(H::confirm_decision(p, after, NO_SPECIAL, 1000 + H::CONFIRM_SETTLE_MS - 1, 2, nullptr) == H::CONFIRM_WAIT,
        "and a matching one is not judged early either");
  CHECK(H::confirm_decision(p, after, NO_SPECIAL, 1000 + H::CONFIRM_SETTLE_MS, 2, &unmet) == H::CONFIRM_DONE &&
            unmet == 0,
        "taken");
  CHECK(H::confirm_decision(p, before, NO_SPECIAL, 1000 + H::CONFIRM_SETTLE_MS, 2, &unmet) == H::CONFIRM_RESEND &&
            unmet == (H::CONFIRM_MODE | H::CONFIRM_SETPOINT),
        "not taken: send again (unmet 0x%03X)", unmet);
  H::UnitView half = view(true, H::MODE_HEAT, 24, 0x01);
  CHECK(H::confirm_decision(p, half, NO_SPECIAL, 6000, 2, &unmet) == H::CONFIRM_RESEND && unmet == H::CONFIRM_SETPOINT,
        "half taken: still sent again");

  p.resends = 1;
  CHECK(H::confirm_decision(p, before, NO_SPECIAL, 6000, 2, nullptr) == H::CONFIRM_RESEND, "second re-send allowed");
  p.resends = 2;
  CHECK(H::confirm_decision(p, before, NO_SPECIAL, 6000, 2, nullptr) == H::CONFIRM_GIVE_UP, "then it gives up");
  CHECK(H::confirm_decision(p, after, NO_SPECIAL, 6000, 2, nullptr) == H::CONFIRM_DONE, "unless it took after all");
  p.resends = 0;
  CHECK(H::confirm_decision(p, before, NO_SPECIAL, 1000 + H::CONFIRM_STALE_MS, 2, nullptr) == H::CONFIRM_GIVE_UP,
        "a command this old is not sent again");
  CHECK(H::confirm_decision(p, after, NO_SPECIAL, 1000 + H::CONFIRM_STALE_MS, 2, nullptr) == H::CONFIRM_DONE,
        "but an old one that took is simply done");

  // The remote: a value that is neither the old one nor the asked one.
  H::UnitView remote = view(true, H::MODE_DRY, 24, 0x01);
  CHECK(H::confirm_decision(p, remote, NO_SPECIAL, 6000, 2, nullptr) == H::CONFIRM_YIELD,
        "mode went somewhere else: someone else has the unit");
  remote = view(true, H::MODE_HEAT, 27, 0x01);
  CHECK(H::confirm_decision(p, remote, NO_SPECIAL, 6000, 2, nullptr) == H::CONFIRM_YIELD, "same for the setpoint");
  // Switched off from the remote: nothing can be expected of a unit that is off.
  remote = view(false, H::MODE_COOL, 24, 0x01);
  CHECK(H::confirm_decision(p, remote, NO_SPECIAL, 6000, 2, nullptr) == H::CONFIRM_DONE, "unit switched off meanwhile");

  // The unit's own behaviour is never a lost command.
  c = H::AcCommand{};
  c.mode = H::MODE_AUTO;
  c.setpoint = 19;
  p = pending(H::intent_from_command(c, H::CONFIRM_SETPOINT), view(true, H::MODE_AUTO, 22, 0x01), 0);
  CHECK(H::confirm_decision(p, view(true, H::MODE_AUTO, 22, 0x01), NO_SPECIAL, 5000, 2, nullptr) == H::CONFIRM_DONE,
        "auto keeps its own setpoint: not sent again");
  c.mode = H::MODE_HEAT;
  c.setpoint = 25;
  c.fan = H::FAN_SPEED_LOW;
  p = pending(H::intent_from_command(c, H::CONFIRM_MODE | H::CONFIRM_SETPOINT | H::CONFIRM_FAN),
              view(true, H::MODE_COOL, 24, 0x01), 0);
  H::UnitView turbo = view(true, H::MODE_COOL, 16, 0x12);
  turbo.special.turbo = true;
  CHECK(H::confirm_decision(p, turbo, NO_SPECIAL, 5000, 2, nullptr) == H::CONFIRM_DONE,
        "turbo forces cool, 16 C, high: not sent again");

  // Power.
  c = H::AcCommand{};
  c.mode = H::MODE_AUTO;
  const H::UnitView off = view(false, H::MODE_COOL, 24, 0x01);
  p = pending(H::intent_from_command(c, H::CONFIRM_MODE | H::CONFIRM_POWER), off, 0);
  CHECK(H::confirm_decision(p, off, NO_SPECIAL, 5000, 2, &unmet) == H::CONFIRM_RESEND && unmet == H::CONFIRM_POWER,
        "still off: power is what is missing");
  CHECK(H::resend_frames(p.intent, unmet) == H::RESEND_POWER_ON_PAIR, "sent again as power-on, then the mode");
  // Issue #168: the power part lands and the mode part does not, so the unit runs in its last mode.
  CHECK(H::confirm_decision(p, view(true, H::MODE_COOL, 24, 0x01), NO_SPECIAL, 5000, 2, &unmet) == H::CONFIRM_RESEND &&
            unmet == H::CONFIRM_MODE,
        "on in the old mode: the mode is sent again");
  CHECK(H::resend_frames(p.intent, unmet) == H::RESEND_COMBINED, "as the plain combined frame");
  p = pending(H::intent_power_off(), view(true, H::MODE_COOL, 24, 0x01), 0);
  CHECK(H::confirm_decision(p, view(true, H::MODE_COOL, 24, 0x01), NO_SPECIAL, 5000, 2, &unmet) == H::CONFIRM_RESEND &&
            H::resend_frames(p.intent, unmet) == H::RESEND_POWER_OFF,
        "still on after off: the power-off frame again");
  CHECK(H::confirm_decision(p, off, NO_SPECIAL, 5000, 2, nullptr) == H::CONFIRM_DONE, "off");
  H::CommandIntent on_only;
  on_only.fields = on_only.known = H::CONFIRM_POWER;
  on_only.want.power_on = true;
  CHECK(H::resend_frames(on_only, H::CONFIRM_POWER) == H::RESEND_POWER_ON_ALONE,
        "power-on alone when no mode was asked");

  // millis() wraps after 49.7 days: ages are differences.
  c = H::AcCommand{};
  p = pending(H::intent_from_command(c, H::CONFIRM_MODE), view(true, H::MODE_HEAT, 24, 0x01), 0xFFFFFF00u);
  CHECK(H::confirm_decision(p, view(true, H::MODE_HEAT, 24, 0x01), NO_SPECIAL, 0x00000100u, 2, nullptr) ==
            H::CONFIRM_WAIT,
        "512 ms across the wrap is still inside the settle time");
  CHECK(H::confirm_decision(p, view(true, H::MODE_HEAT, 24, 0x01), NO_SPECIAL, 0x00001000u, 2, nullptr) ==
            H::CONFIRM_RESEND,
        "and 4.3 s across it is judged");

  // The settle time counts from the wire, not from the queue.
  p = pending(H::intent_from_command(c, H::CONFIRM_MODE), view(true, H::MODE_HEAT, 24, 0x01), 1000);
  H::pending_on_wire(&p, 2500);
  CHECK(H::confirm_decision(p, view(true, H::MODE_HEAT, 24, 0x01), NO_SPECIAL, 1000 + H::CONFIRM_SETTLE_MS, 2,
                            nullptr) == H::CONFIRM_WAIT,
        "a frame that left the wire 1.5 s late is judged 1.5 s later");
  H::PendingCommand idle;
  H::pending_on_wire(&idle, 2500);
  CHECK(!idle.active && idle.sent_ms == 0, "nothing waiting, nothing touched");
}

// ---- A newer command takes over -----------------------------------------------------------------
static void test_supersede() {
  printf("-- a newer command takes over from the one still waiting\n");
  const H::UnitView cool24 = view(true, H::MODE_COOL, 24, 0x01);
  H::AcCommand c;
  c.mode = H::MODE_HEAT;
  H::PendingCommand p = pending(H::intent_from_command(c, H::CONFIRM_MODE), cool24, 0);
  p.resends = 2;

  // Heat (lost), then dry: only dry is ever checked or sent again.
  c.mode = H::MODE_DRY;
  H::pending_begin(&p, H::intent_from_command(c, H::CONFIRM_MODE), cool24, 1500);
  CHECK(p.intent.want.mode == H::MODE_DRY && p.resends == 0 && p.sent_ms == 1500, "newest value, fresh allowance");
  uint16_t unmet = 0;
  CHECK(H::confirm_decision(p, view(true, H::MODE_HEAT, 24, 0x01), NO_SPECIAL, 6000, 2, &unmet) == H::CONFIRM_RESEND,
        "the unit sits in the FIRST request: that is a lost second command, not the remote");
  H::AcCommand shadow;
  H::intent_to_command(p.intent, false, &shadow);
  CHECK(shadow.mode == H::MODE_DRY, "and what goes out again is the newest request");

  // A second write to another field joins the first: both are checked, with the newest shadow.
  c = H::AcCommand{};
  c.mode = H::MODE_HEAT;
  p = pending(H::intent_from_command(c, H::CONFIRM_MODE), cool24, 0);
  c.setpoint = 21;
  H::pending_begin(&p, H::intent_from_command(c, H::CONFIRM_SETPOINT), cool24, 800);
  CHECK(p.intent.fields == (H::CONFIRM_MODE | H::CONFIRM_SETPOINT), "mode, then setpoint: both wait");
  CHECK(H::confirm_decision(p, view(true, H::MODE_COOL, 24, 0x01), NO_SPECIAL, 6000, 2, &unmet) == H::CONFIRM_RESEND &&
            unmet == (H::CONFIRM_MODE | H::CONFIRM_SETPOINT),
        "both lost: both unmet");
  CHECK(H::confirm_decision(p, view(true, H::MODE_DRY, 24, 0x01), NO_SPECIAL, 6000, 2, nullptr) == H::CONFIRM_YIELD,
        "the mode was asked once, so a third value there is still the remote");

  // Off drops everything else that was asked.
  H::pending_begin(&p, H::intent_power_off(), cool24, 1200);
  CHECK(p.intent.fields == H::CONFIRM_POWER && !p.intent.want.power_on, "off replaces the lot");
  CHECK(H::confirm_decision(p, view(false, H::MODE_COOL, 24, 0x01), NO_SPECIAL, 6000, 2, nullptr) == H::CONFIRM_DONE,
        "and is all that is checked");

  // Off, then a setpoint for later (the unit stays off): power stays "off", the setpoint is moot.
  c = H::AcCommand{};
  c.setpoint = 27;
  H::pending_begin(&p, H::intent_from_command(c, H::CONFIRM_SETPOINT), cool24, 1500);
  CHECK((p.intent.fields & H::CONFIRM_POWER) != 0 && !p.intent.want.power_on, "off is still what was asked of power");
  CHECK(H::confirm_decision(p, cool24, NO_SPECIAL, 6000, 2, &unmet) == H::CONFIRM_RESEND &&
            H::resend_frames(p.intent, unmet) == H::RESEND_POWER_OFF,
        "still on: the off frame goes out again, not a power-on");

  // Off, then a mode: the mode request switches the unit on, and that is the newest word on power.
  H::pending_begin(&p, H::intent_power_off(), cool24, 0);
  c = H::AcCommand{};
  c.mode = H::MODE_AUTO;
  H::pending_begin(&p, H::intent_from_command(c, H::CONFIRM_MODE | H::CONFIRM_POWER), cool24, 700);
  CHECK(p.intent.want.power_on && p.intent.fields == (H::CONFIRM_POWER | H::CONFIRM_MODE),
        "off then auto: on, in auto");

  // On with a mode, then a setpoint: the power request is kept.
  c = H::AcCommand{};
  c.mode = H::MODE_HEAT;
  p = pending(H::intent_from_command(c, H::CONFIRM_MODE | H::CONFIRM_POWER), view(false, H::MODE_COOL, 24, 0x01), 0);
  c.setpoint = 20;
  H::pending_begin(&p, H::intent_from_command(c, H::CONFIRM_SETPOINT), view(false, H::MODE_COOL, 24, 0x01), 500);
  CHECK(p.intent.want.power_on && (p.intent.fields & H::CONFIRM_POWER) != 0, "power-on survives the second write");
  CHECK(H::confirm_decision(p, view(false, H::MODE_COOL, 24, 0x01), NO_SPECIAL, 6000, 2, &unmet) == H::CONFIRM_RESEND &&
            H::resend_frames(p.intent, unmet) == H::RESEND_POWER_ON_PAIR,
        "and a unit still off gets power-on plus the combined frame");
}

// ---- Special modes ------------------------------------------------------------------------------
static void test_special_plan() {
  printf("-- special modes: the plan to a state, and the plan again after a lost write\n");
  // The refactor: a preset plan is the plan to that row's state.
  int steps = 0;
  for (size_t from = 0; from < H::PRESET_COUNT; from++) {
    for (size_t to = 0; to < H::PRESET_COUNT; to++) {
      H::SpecialState now;
      now.eco = H::PRESETS[from].eco;
      now.turbo = H::PRESETS[from].turbo;
      now.mute = H::PRESETS[from].mute;
      now.sleep = H::PRESETS[from].sleep;
      H::SpecialState want;
      want.eco = H::PRESETS[to].eco;
      want.turbo = H::PRESETS[to].turbo;
      want.mute = H::PRESETS[to].mute;
      want.sleep = H::PRESETS[to].sleep;
      H::SpecialOp a[H::PRESET_PLAN_MAX], b[H::PRESET_PLAN_MAX];
      size_t na = H::preset_plan(now, (uint8_t) to, a);
      size_t nb = H::special_plan(now, want, b);
      bool same = na == nb && na <= H::PRESET_PLAN_MAX;
      for (size_t i = 0; same && i < na; i++)
        same = a[i].kind == b[i].kind && a[i].value == b[i].value;
      CHECK(same, "preset %zu -> %zu: same plan either way", from, to);
      // Lose any one write of the plan: planning again from what the unit then reports still ends
      // on the target, in no more writes than a plan holds.
      for (size_t lost = 0; lost < na; lost++) {
        H::SpecialState unit = now;
        for (size_t i = 0; i < lost; i++)
          H::special_apply(&unit, a[i]);
        H::SpecialState projected = unit;
        H::special_apply(&projected, a[lost]);  // the hub believes it landed
        H::SpecialState wanted = H::special_wanted(projected, a + lost + 1, na - lost - 1);
        CHECK(wanted.eco == want.eco && wanted.turbo == want.turbo && wanted.mute == want.mute &&
                  wanted.sleep == want.sleep,
              "preset %zu -> %zu: the wanted state is the target whatever was lost", from, to);
        // A lost write that only re-asserted a value (the sleep profile sent again after a byte 33
        // write) leaves this model on the target already, and then nothing is planned.
        const bool there =
            unit.eco == want.eco && unit.turbo == want.turbo && unit.mute == want.mute && unit.sleep == want.sleep;
        H::SpecialOp again[H::PRESET_PLAN_MAX];
        size_t n = H::special_plan(unit, wanted, again);
        for (size_t i = 0; i < n; i++)
          H::special_apply(&unit, again[i]);
        CHECK((n >= 1 || there) && n <= H::PRESET_PLAN_MAX && unit.eco == want.eco && unit.turbo == want.turbo &&
                  unit.mute == want.mute && unit.sleep == want.sleep,
              "preset %zu -> %zu, write %zu lost: the second plan lands", from, to, lost);
        steps++;
      }
    }
  }
  printf("  %d lost-write cases planned again\n", steps);

  // A user's write joining the queue: what it makes pointless goes.
  {
    const H::SpecialState none;
    H::SpecialState turbo_on;
    turbo_on.turbo = true;
    H::SpecialOp q[4];
    size_t n = 0;
    CHECK(H::special_queue_push(none, q, &n, 4, {H::SPECIAL_OP_MUTE, 1}) && n == 1, "first write queued");
    CHECK(H::special_queue_push(none, q, &n, 4, {H::SPECIAL_OP_MUTE, 0}) && n == 1 && q[0].value == 0,
          "quiet on then off: the off replaces the on");
    CHECK(H::special_queue_push(none, q, &n, 4, {H::SPECIAL_OP_SLEEP, 2}) && n == 2, "another kind is added");
    CHECK(H::special_queue_push(none, q, &n, 4, {H::SPECIAL_OP_MUTE, 1}) && n == 2 &&
              q[0].kind == H::SPECIAL_OP_SLEEP && q[1].kind == H::SPECIAL_OP_MUTE && q[1].value == 1,
          "the newest write goes last, the one it replaces goes");
    // Byte 33 is one field with four values: eco on also clears turbo, so with turbo on, eco on
    // followed by eco off is not the same as eco off alone, and both writes stay.
    n = 0;
    H::special_queue_push(turbo_on, q, &n, 4, {H::SPECIAL_OP_FEATURE, H::FEATURE_ECO});
    CHECK(H::special_queue_push(turbo_on, q, &n, 4, {H::SPECIAL_OP_FEATURE, H::FEATURE_ECO_OFF}) && n == 2,
          "turbo on: eco on, eco off keeps both (the first one is what clears turbo)");
    n = 0;
    H::special_queue_push(none, q, &n, 4, {H::SPECIAL_OP_FEATURE, H::FEATURE_ECO});
    CHECK(H::special_queue_push(none, q, &n, 4, {H::SPECIAL_OP_FEATURE, H::FEATURE_ECO_OFF}) && n == 1 &&
              q[0].value == H::FEATURE_ECO_OFF,
          "nothing on: eco on, eco off is the eco off alone");
    CHECK(H::special_queue_push(none, q, &n, 4, {H::SPECIAL_OP_FEATURE, H::FEATURE_TURBO}) && n == 1 &&
              q[0].value == H::FEATURE_TURBO,
          "then turbo on: turbo alone");
    // Whatever the order of requests, the merged queue ends where the unmerged one would.
    int cases = 0;
    for (unsigned start = 0; start < 16; start++) {
      for (unsigned seq = 0; seq < 7 * 7 * 7 * 7 * 7 * 7; seq++) {
        static const H::SpecialOp OPS[7] = {{H::SPECIAL_OP_FEATURE, H::FEATURE_NONE},
                                            {H::SPECIAL_OP_FEATURE, H::FEATURE_ECO},
                                            {H::SPECIAL_OP_FEATURE, H::FEATURE_TURBO},
                                            {H::SPECIAL_OP_FEATURE, H::FEATURE_ECO_OFF},
                                            {H::SPECIAL_OP_MUTE, 0},
                                            {H::SPECIAL_OP_MUTE, 1},
                                            {H::SPECIAL_OP_SLEEP, 2}};
        H::SpecialState from;
        from.eco = (start & 1) != 0;
        from.turbo = (start & 2) != 0;
        from.mute = (start & 4) != 0;
        from.sleep = (start & 8) != 0 ? 1 : 0;
        H::SpecialState plain = from;
        H::SpecialOp merged[8];
        size_t len = 0;
        bool fits = true;
        unsigned rest = seq;
        H::SpecialOp last{};
        for (int k = 0; k < 6; k++, rest /= 7) {
          last = OPS[rest % 7];
          H::special_apply(&plain, last);
          fits = fits && H::special_queue_push(from, merged, &len, 4, last);
        }
        const H::SpecialState got = H::special_wanted(from, merged, len);
        cases++;
        if (!fits || len == 0 || merged[len - 1].kind != last.kind || merged[len - 1].value != last.value ||
            got.eco != plain.eco || got.turbo != plain.turbo || got.mute != plain.mute || got.sleep != plain.sleep) {
          CHECK(false, "start %u, sequence %u: merged queue of %zu ends elsewhere, or lost the newest write", start,
                seq, len);
          break;
        }
      }
    }
    CHECK(cases == 16 * 117649, "%d request sequences end where the unmerged queue would, in at most four writes",
          cases);
    n = 0;
    H::special_queue_push(none, q, &n, 1, {H::SPECIAL_OP_MUTE, 1});
    CHECK(!H::special_queue_push(none, q, &n, 1, {H::SPECIAL_OP_SLEEP, 1}) && n == 1,
          "a write that does not fit is refused and the queue is left alone");
  }

  // A write the user has since reversed is not planned again.
  H::SpecialState unit;  // nothing on, and the eco write was lost
  H::SpecialState projected;
  projected.eco = true;
  H::SpecialOp queued[1] = {{H::SPECIAL_OP_FEATURE, H::FEATURE_ECO_OFF}};
  H::SpecialOp out[H::PRESET_PLAN_MAX];
  CHECK(H::special_plan(unit, H::special_wanted(projected, queued, 1), out) == 0,
        "eco on (lost), then eco off: nothing left to send");
}

// ---- Scenarios ----------------------------------------------------------------------------------
enum FrameKind { F_COMBINED, F_POWER_ON, F_POWER_OFF, F_MUTE, F_SLEEP };
struct Frame {
  uint32_t t;
  FrameKind kind;
  H::AcCommand cmd;
  uint8_t value;
};

// The unit, with the behaviours that must not be mistaken for a lost command.
struct Unit {
  H::UnitView v;
  int lose = 0;                        // frames to lose from now on
  bool takes_nothing = false;          // answers and ignores every command
  bool one_frame_power = true;         // false: a unit that ignores a combined frame while off, power bits or not
  bool takes_no_setpoint_off = false;  // true: an off unit that ignores the setpoint as well
  uint32_t last_special = 0;
  bool special_seen = false;
  std::vector<Frame> heard;

  // The unit swallows a special-mode command within about 8 s of the previous one.
  bool debounced(uint32_t now) {
    bool swallow = special_seen && now - last_special < 8000;
    if (!swallow) {
      special_seen = true;
      last_special = now;
    }
    return swallow;
  }

  void receive(const Frame &f) {
    heard.push_back(f);
    if (lose > 0) {
      lose--;
      return;
    }
    if (takes_nothing)
      return;
    switch (f.kind) {
      case F_POWER_ON:
        v.power_on = true;
        return;
      case F_POWER_OFF:
        v.power_on = false;
        return;
      case F_MUTE:
        if (!v.power_on || debounced(f.t))
          return;
        v.special.mute = f.value != 0;
        if (v.special.mute)
          v.special.sleep = 0;
        return;
      case F_SLEEP:
        if (!v.power_on || debounced(f.t))
          return;
        v.special.sleep = f.value;
        if (f.value != 0)
          v.special.mute = false;
        return;
      case F_COMBINED:
        break;
    }
    if (!v.power_on) {
      if (!f.cmd.power_on || !one_frame_power) {
        // An off unit takes the setpoint of a combined frame and nothing else of it (seen on a unit
        // in heat, 2026-12-11, issue 263).
        if (!takes_no_setpoint_off && (f.cmd.mode == H::MODE_COOL || f.cmd.mode == H::MODE_HEAT))
          v.setpoint_c = f.cmd.setpoint;
        return;
      }
      v.power_on = true;
    }
    // Byte 33: a change of eco or turbo is a special-mode command.
    H::SpecialState s = v.special;
    H::special_apply(&s, {H::SPECIAL_OP_FEATURE, (uint8_t) f.cmd.feature});
    if ((s.eco != v.special.eco || s.turbo != v.special.turbo) && !debounced(f.t)) {
      v.special.eco = s.eco;
      v.special.turbo = s.turbo;
    }
    v.mode = f.cmd.mode;
    if (v.mode == H::MODE_COOL || v.mode == H::MODE_HEAT)
      v.setpoint_c = f.cmd.setpoint;  // auto, dry and fan-only keep the unit's own
    if (v.mode != H::MODE_DRY) {
      for (const auto &row : H::FAN_TABLE)
        if (row.cmd == f.cmd.fan)
          v.fan_raw = row.raw;
      if (f.cmd.fan == H::FAN_SPEED_AUTO)
        v.fan_raw = H::FAN_RAW_AUTO;
    }
    v.vswing = f.cmd.vswing == H::SWING_MODE_SWING;
  }

  // What the status frame reports: turbo, quiet and sleep show through.
  H::UnitView report() const {
    H::UnitView r = v;
    if (r.special.turbo) {
      r.mode = H::MODE_COOL;
      r.setpoint_c = 16;
      r.fan_raw = 0x12;
    } else if (r.special.mute) {
      r.fan_raw = 0x02;
    } else if (r.special.sleep != 0) {
      r.fan_raw = 0x0A;
    }
    return r;
  }
};

// A status frame as the tracker receives it, from what the model unit reports.
static H::AcState status_of(const H::UnitView &v) {
  H::AcState st;
  st.valid = true;
  st.power_on = v.power_on;
  st.mode = v.mode;
  st.setpoint_c = v.setpoint_c;
  st.fan_raw = v.fan_raw;
  st.vswing_on = v.vswing;
  st.hswing_on = v.hswing;
  st.eco_on = v.special.eco;
  st.turbo_on = v.special.turbo;
  st.mute_on = v.special.mute;
  st.sleep_raw = (uint8_t) (v.special.sleep * 2);
  st.sleep_on = v.special.sleep != 0;
  return st;
}

// The hub's command tracker with the model unit behind it. Frames reach the unit at once: the
// scheduler's part (the wait for the command slot, the re-send of an unanswered frame) is covered
// by test_esphome_bus.cpp and test_esphome_bus_stress.cpp.
struct Rig : H::CommandSink {
  Unit *unit;
  uint32_t now = 100000;
  H::CommandTracker t;
  // What an entity is about to ask for: the shadow, copied when the first field is set.
  H::AcCommand next;
  bool next_open = false;
  H::AcCommand &want() {
    if (!next_open)
      next = t.cmd();
    next_open = true;
    return next;
  }
  int refuse = 0;  // sends the bus will not queue from now on
  int sends = 0;   // frames handed to the bus, heard by the unit or not
  int preset_events = 0;
  void on_command_event(H::CommandEvent event, uint16_t row, uint16_t) override {
    if (event == H::CommandEvent::PRESET_QUEUED) {
      preset_events++;
      CHECK(row < H::PRESET_COUNT, "the row a preset event names is in the table (%u)", row);
    }
  }
  bool lost_edge = false;
  bool link_up = true;
  H::UnitView shown;  // what the entities show

  explicit Rig(Unit *u) : unit(u) {
    t.set_sink(this);
    pass(true);
  }
  // The scheduler's part, as far as the tracker sees it: a ticket per frame, and with `wire_ms`
  // set, the report that the frame's transaction ended that much later.
  uint32_t wire_ms = 0;
  bool answered = true;  // whether the unit answers the frames it is sent
  H::BusTicket next_ticket = 0;
  std::vector<std::pair<H::BusTicket, uint32_t>> flying;
  H::BusTicket tx(FrameKind kind, const H::AcCommand &c, uint8_t value) {
    if (refuse > 0) {
      refuse--;
      return H::BUS_TICKET_NONE;
    }
    sends++;
    if (link_up)
      unit->receive({now, kind, c, value});
    if (wire_ms != 0)
      flying.emplace_back(next_ticket + 1, now + wire_ms);
    return ++next_ticket;
  }
  H::BusTicket send_combined(const H::AcCommand &c) override { return tx(F_COMBINED, c, 0); }
  H::BusTicket send_power(bool on) override { return tx(on ? F_POWER_ON : F_POWER_OFF, t.cmd(), 0); }
  H::BusTicket send_mute(bool on) override { return tx(F_MUTE, t.cmd(), on ? 1 : 0); }
  H::BusTicket send_sleep(uint8_t profile) override { return tx(F_SLEEP, t.cmd(), profile); }

  bool holdoff() const { return t.in_holdoff(now); }
  bool busy() const { return t.special_busy(); }
  int retries() const { return (int) t.command_retries(); }
  int failed() const { return (int) t.failed_commands(); }

  // climate control(), the switches and the select
  bool user(uint16_t fields, bool power_on) {
    want();
    next_open = false;
    return t.send_user_command(next, fields, power_on, now);
  }
  bool user_off() { return t.send_user_power_off(now); }
  bool user_special(const H::SpecialOp &op) { return t.enqueue_special(op, now); }
  bool user_preset(uint8_t target) { return t.request_preset(target, now); }

  // HisenseAC::loop(): the link edge, the queue and a status frame, when there is one.
  void pass(bool with_status) {
    const bool edge = lost_edge;
    lost_edge = false;
    if (!with_status || !link_up) {
      t.loop_pass(edge, nullptr, now);
      return;
    }
    const H::UnitView reported = unit->report();
    const H::AcState st = status_of(reported);
    t.loop_pass(edge, &st, now);
    if (!holdoff())
      shown = reported;
  }
  // The scheduler reports the link lost. The hub hears of it on its next loop pass.
  void link_lost() {
    link_up = false;
    lost_edge = true;
  }
  // One bus cycle per second: the special queue gets its turn every 100 ms, a status frame at the end.
  void run(uint32_t ms) {
    for (uint32_t i = 0; i < ms; i += 100) {
      now += 100;
      for (size_t f = 0; f < flying.size();) {
        if (flying[f].second == now) {
          t.on_command_done(flying[f].first, answered, now);
          flying.erase(flying.begin() + (long) f);
        } else {
          f++;
        }
      }
      pass(now % 1000 == 0);
    }
  }
};

static size_t count(const Unit &u, FrameKind k, size_t from = 0) {
  size_t n = 0;
  for (size_t i = from; i < u.heard.size(); i++)
    n += u.heard[i].kind == k;
  return n;
}

static Unit running(H::Mode mode = H::MODE_COOL) {
  Unit u;
  u.v = view(true, mode, 24, 0x01);
  return u;
}

static void test_scenarios() {
  printf("-- scenarios: the hub's decisions against a unit that loses and overrides commands\n");
  {  // Issue 263: off with a setpoint is the power frame, then the setpoint. Both land, nothing more.
    Unit u = running();
    Rig h(&u);
    CHECK(h.user_off(), "off is queued");
    h.want().setpoint = 26;
    CHECK(h.user(H::CONFIRM_SETPOINT, false), "and the setpoint after it");
    CHECK(u.heard.size() == 2 && u.heard[0].kind == F_POWER_OFF && u.heard[1].kind == F_COMBINED &&
              !u.heard[1].cmd.power_on,
          "power frame first, then a combined frame with no power bits");
    h.run(20000);
    CHECK(!u.v.power_on && u.v.setpoint_c == 26 && h.retries() == 0 && h.failed() == 0 && !h.t.main_pending().active,
          "the unit is off at 26: no re-send");
    CHECK(!h.t.power_expected(), "and off is what the hub expects");
  }
  {  // The same with the power frame lost: the setpoint lands on a running unit, the off is sent again.
    Unit u = running();
    Rig h(&u);
    u.lose = 1;
    h.user_off();
    h.want().setpoint = 26;
    h.user(H::CONFIRM_SETPOINT, false);
    h.run(20000);
    CHECK(!u.v.power_on && u.v.setpoint_c == 26 && h.retries() == 1 && h.failed() == 0,
          "off is sent again once, the setpoint is not lost (%zu frames)", u.heard.size());
    CHECK(u.heard.size() == 3 && u.heard[2].kind == F_POWER_OFF, "the re-send is the power frame alone");
  }
  {  // A unit that does not take a setpoint while off: no re-send either, off is all it can show.
    Unit u = running();
    Rig h(&u);
    u.takes_no_setpoint_off = true;
    h.user_off();
    h.want().setpoint = 26;
    h.user(H::CONFIRM_SETPOINT, false);
    h.run(20000);
    CHECK(!u.v.power_on && u.v.setpoint_c == 24 && u.heard.size() == 2 && h.retries() == 0 && h.failed() == 0,
          "two frames, then quiet: an off unit is judged on power alone");
  }
  {  // The plain case costs nothing: one frame, no re-send.
    Unit u = running();
    Rig h(&u);
    h.want().setpoint = 26;
    h.user(H::CONFIRM_SETPOINT, false);
    h.run(20000);
    CHECK(u.heard.size() == 1 && h.retries() == 0 && h.failed() == 0 && u.v.setpoint_c == 26, "taken: one frame");
  }
  {  // The 1-in-52 case: the unit answers and does not apply.
    Unit u = running();
    Rig h(&u);
    u.lose = 1;
    h.want().setpoint = 26;
    h.user(H::CONFIRM_SETPOINT, false);
    h.run(3000);
    CHECK(h.shown.setpoint_c == 24 && h.holdoff(), "entity still holds the request");
    h.run(17000);
    CHECK(u.heard.size() == 2 && h.retries() == 1 && h.failed() == 0, "lost once: sent again once (%zu frames)",
          u.heard.size());
    CHECK(u.v.setpoint_c == 26 && h.shown.setpoint_c == 26 && !h.t.main_pending().active, "and it lands");
    CHECK(u.heard[1].t - u.heard[0].t >= H::CONFIRM_SETTLE_MS && u.heard[1].t - u.heard[0].t <= 5000,
          "re-send follows the first by %u ms", (unsigned) (u.heard[1].t - u.heard[0].t));
  }
  {  // Never taken: bounded, loud, and the entity shows the truth.
    Unit u = running();
    Rig h(&u);
    u.takes_nothing = true;
    h.want().mode = H::MODE_HEAT;
    h.user(H::CONFIRM_MODE, false);
    h.run(60000);
    CHECK(u.heard.size() == 3 && h.retries() == 2 && h.failed() == 1, "three frames, then it gives up (%zu, %d, %d)",
          u.heard.size(), h.retries(), h.failed());
    CHECK(h.shown.mode == H::MODE_COOL && h.t.cmd().mode == H::MODE_COOL,
          "entity and shadow are back on the real mode");
    CHECK(u.heard.back().t - u.heard.front().t <= 10000, "all within %u ms",
          (unsigned) (u.heard.back().t - u.heard.front().t));
  }
  {  // A newer command supersedes the pending retry.
    Unit u = running();
    Rig h(&u);
    u.lose = 1;
    h.want().mode = H::MODE_HEAT;
    h.user(H::CONFIRM_MODE, false);
    h.run(2000);
    h.want().mode = H::MODE_DRY;
    h.user(H::CONFIRM_MODE, false);
    h.run(30000);
    bool heat_after = false;
    for (size_t i = 1; i < u.heard.size(); i++)
      heat_after |= u.heard[i].cmd.mode == H::MODE_HEAT;
    CHECK(!heat_after && u.v.mode == H::MODE_DRY && h.retries() == 0, "heat (lost) then dry: heat is never sent again");
  }
  {  // Rapid toggling inside the hold-off: the last word wins and is the only thing re-sent.
    Unit u = running();
    Rig h(&u);
    h.user_off();
    h.run(500);
    h.want().mode = H::MODE_AUTO;
    u.lose = 1;
    h.user(H::CONFIRM_MODE, true);
    h.run(30000);
    CHECK(u.v.power_on && u.v.mode == H::MODE_AUTO && h.failed() == 0, "off, then auto (lost): on, in auto");
    CHECK(count(u, F_POWER_OFF) == 1, "the off is not sent again against the newer request");
  }
  {  // Power and mode in one frame.
    Unit u;
    u.v = view(false, H::MODE_COOL, 24, 0x01);
    Rig h(&u);
    h.want().mode = H::MODE_HEAT;
    h.user(H::CONFIRM_MODE, true);
    h.run(20000);
    CHECK(u.heard.size() == 1 && u.heard[0].kind == F_COMBINED && u.heard[0].cmd.power_on, "one frame carries both");
    CHECK(u.v.power_on && u.v.mode == H::MODE_HEAT && h.retries() == 0, "and the unit is on, in heat");
  }
  {  // A unit that does not take the one-frame form gets the proven pair on the re-send.
    Unit u;
    u.v = view(false, H::MODE_COOL, 24, 0x01);
    u.one_frame_power = false;
    Rig h(&u);
    h.want().mode = H::MODE_AUTO;
    h.user(H::CONFIRM_MODE, true);
    h.run(20000);
    CHECK(u.heard.size() == 3 && u.heard[1].kind == F_POWER_ON && u.heard[2].kind == F_COMBINED &&
              !u.heard[2].cmd.power_on,
          "fallback: literal power-on, then the plain combined frame (%zu frames)", u.heard.size());
    CHECK(u.v.power_on && u.v.mode == H::MODE_AUTO && h.retries() == 1 && h.failed() == 0, "on, in auto, one re-send");
  }
  {  // Power off that the unit misses.
    Unit u = running();
    Rig h(&u);
    u.lose = 1;
    h.user_off();
    h.run(20000);
    CHECK(count(u, F_POWER_OFF) == 2 && !u.v.power_on && h.retries() == 1, "off lost once: sent again, unit off");
  }
  {  // Auto pins its own setpoint: no re-send, no failure.
    Unit u = running(H::MODE_AUTO);
    Rig h(&u);
    h.want().setpoint = 19;
    h.user(H::CONFIRM_SETPOINT, false);
    h.run(20000);
    CHECK(u.heard.size() == 1 && h.retries() == 0 && h.failed() == 0, "auto keeps 24: not a lost command");
    CHECK(h.shown.setpoint_c == 24, "and the entity shows the unit's setpoint");
  }
  {  // Someone uses the remote while a command waits.
    Unit u = running();
    Rig h(&u);
    u.lose = 1;
    h.want().mode = H::MODE_HEAT;
    h.user(H::CONFIRM_MODE, false);
    h.run(1500);
    u.v.mode = H::MODE_FAN;  // the remote
    h.run(30000);
    CHECK(u.heard.size() == 1 && h.retries() == 0 && u.v.mode == H::MODE_FAN, "the remote's choice is left alone");
  }
  {  // Dead bus: nothing is re-sent, and nothing is sent when it comes back.
    Unit u = running();
    Rig h(&u);
    u.lose = 1;
    h.want().mode = H::MODE_HEAT;
    h.user(H::CONFIRM_MODE, false);
    h.user_special({H::SPECIAL_OP_MUTE, 1});
    h.run(1000);
    size_t before = u.heard.size();
    int sends = h.sends;
    h.link_lost();
    h.run(30000);
    h.link_up = true;
    h.run(30000);
    CHECK(u.heard.size() == before && h.sends == sends && h.retries() == 0, "no frame after the link dropped (%zu)",
          u.heard.size() - before);
    CHECK(h.failed() >= 1 && !h.t.main_pending().active && !h.t.special_pending().active && h.t.special_queued() == 0,
          "the open commands are counted as failed and forgotten");
  }
  {  // The observed failure: "preset none, got quiet". The mute-off write is swallowed.
    Unit u = running();
    u.v.special.mute = true;
    Rig h(&u);
    u.lose = 1;
    h.user_preset(H::PRESET_NONE);
    h.run(8000);
    CHECK(u.v.special.mute && h.busy(), "lost, and the preset entity is still held");
    h.run(30000);
    CHECK(!u.v.special.mute && count(u, F_MUTE) == 2 && h.retries() == 1 && h.failed() == 0,
          "sent again: quiet is off");
    CHECK(u.heard[1].t - u.heard[0].t >= H::SPECIAL_SETTLE_MS, "the re-send respects the debounce (%u ms apart)",
          (unsigned) (u.heard[1].t - u.heard[0].t));
    CHECK(!h.busy() && !h.shown.special.mute, "and the entity reads none");
  }
  {  // A multi-write preset with its first write lost: the plan is made again and lands.
    Unit u = running();
    u.v.special.mute = true;
    u.v.special.eco = true;
    Rig h(&u);
    u.lose = 1;
    h.user_preset(H::PRESET_FIRST_SLEEP + 2);  // eco_quiet -> sleep_old: eco off, mute off, sleep 2
    h.run(90000);
    CHECK(!u.v.special.eco && !u.v.special.mute && u.v.special.sleep == 2 && h.failed() == 0,
          "eco_quiet to sleep_old with a lost write: lands (eco=%d mute=%d sleep=%u)", u.v.special.eco,
          u.v.special.mute, u.v.special.sleep);
    for (size_t i = 1; i < u.heard.size(); i++)
      CHECK(u.heard[i].t - u.heard[i - 1].t >= H::SPECIAL_SETTLE_MS, "special write %zu is %u ms after the last", i,
            (unsigned) (u.heard[i].t - u.heard[i - 1].t));
  }
  {  // A special write the unit never takes: one re-send, then it gives up.
    Unit u = running();
    Rig h(&u);
    u.takes_nothing = true;
    h.user_special({H::SPECIAL_OP_FEATURE, H::FEATURE_ECO});
    h.run(120000);
    CHECK(u.heard.size() == 2 && h.retries() == 1 && h.failed() == 1, "eco never taken: two frames, one failure (%zu)",
          u.heard.size());
    CHECK(!h.busy() && !h.shown.special.eco && !h.t.projected_special().eco,
          "entity and projection are back on the truth");
  }
  {  // The user changes their mind while the first special write is unconfirmed.
    Unit u = running();
    Rig h(&u);
    u.lose = 1;
    h.user_preset(H::PRESET_QUIET);  // mute on, lost
    h.run(2000);
    h.user_preset(H::PRESET_ECO);  // planned from "quiet is on": eco on, mute off
    h.run(90000);
    CHECK(u.v.special.eco && !u.v.special.mute && h.failed() == 0, "quiet (lost) then eco: ends on eco");
    bool mute_on_again = false;
    for (size_t i = 1; i < u.heard.size(); i++)
      mute_on_again |= u.heard[i].kind == F_MUTE && u.heard[i].value == 1;
    CHECK(!mute_on_again, "the superseded quiet is never sent again");
  }
  {  // Turbo forces cool, 16 C, high. A setpoint written just before it engages is not chased.
    Unit u = running(H::MODE_HEAT);
    Rig h(&u);
    h.want().setpoint = 28;
    h.user(H::CONFIRM_SETPOINT, false);
    h.user_special({H::SPECIAL_OP_FEATURE, H::FEATURE_TURBO});
    h.run(40000);
    CHECK(u.v.special.turbo && h.retries() == 0 && h.failed() == 0, "turbo on: nothing re-sent, nothing failed");
    size_t frames = u.heard.size();
    h.user_special({H::SPECIAL_OP_FEATURE, H::FEATURE_NONE});
    h.run(40000);
    CHECK(!u.v.special.turbo && h.retries() == 0 && h.failed() == 0 && u.heard.size() == frames + 1,
          "turbo off: one frame, the unit staying in cool is not a fault");
  }
  {  // Quiet pins the fan: a mode change under quiet does not chase the fan.
    Unit u = running();
    u.v.special.mute = true;
    Rig h(&u);
    h.want().mode = H::MODE_HEAT;
    h.want().fan = H::FAN_SPEED_HIGH;
    h.user(H::CONFIRM_MODE | H::CONFIRM_FAN, false);
    h.run(20000);
    CHECK(u.heard.size() == 1 && h.retries() == 0 && h.failed() == 0, "fan under quiet reads 0x02: not a lost command");
  }
  {  // A finished frame is credited to the command it belongs to, and to no other.
    Unit u = running();
    Rig h(&u);
    h.wire_ms = 100;
    u.lose = 1;
    h.want().setpoint = 26;
    h.user(H::CONFIRM_SETPOINT, false);
    h.run(2500);
    h.send_mute(false);  // a frame the tracker does not track, ending 2.6 s after the command
    h.run(20000);
    CHECK(u.heard.size() == 3 && u.heard[2].kind == F_COMBINED && u.v.setpoint_c == 26, "lost once, sent again, taken");
    CHECK(u.heard.size() == 3 && u.heard[2].t - u.heard[0].t <= 5000,
          "an unrelated frame does not restart the wait: the re-send is %u ms after the first",
          u.heard.size() == 3 ? (unsigned) (u.heard[2].t - u.heard[0].t) : 0);
  }
  {  // A special-mode write whose turn comes in the pass that reports the link lost is not sent.
    Unit u = running();
    Rig h(&u);
    h.user_special({H::SPECIAL_OP_MUTE, 1});  // due at once: nothing was sent before it
    h.link_lost();
    h.run(100);
    CHECK(h.sends == 0, "nothing goes out into the silence (%d frame(s))", h.sends);
    CHECK(h.failed() == 1 && !h.busy(), "the write is dropped and counted, once");
  }
  {  // A request made while the unit is not answering is refused, not carried out when it returns.
    Unit u = running();
    Rig h(&u);
    h.link_lost();
    h.run(8000);
    h.want().setpoint = 30;
    CHECK(!h.user(H::CONFIRM_SETPOINT, false), "a setpoint is refused");
    CHECK(!h.user_off(), "power off is refused");
    CHECK(!h.user_special({H::SPECIAL_OP_FEATURE, H::FEATURE_ECO}), "a special mode is refused");
    CHECK(!h.user_preset(H::PRESET_QUIET), "a preset is refused");
    CHECK(!h.t.send_combined(), "and so is the display preference frame");
    CHECK(h.sends == 0 && !h.t.main_pending().active && !h.busy() && !h.holdoff(), "nothing is sent, tracked or held");
    h.link_up = true;  // the unit is back 4 s later, well inside the 20 s a command stays fresh
    h.run(30000);
    CHECK(h.sends == 0 && u.v.setpoint_c == 24 && u.v.power_on && h.failed() == 0 && h.retries() == 0,
          "nothing is carried out when the unit returns (%d frame(s))", h.sends);
    h.want().setpoint = 30;
    CHECK(h.user(H::CONFIRM_SETPOINT, false), "and requests are taken again");
    h.run(10000);
    CHECK(u.v.setpoint_c == 30, "the unit goes to 30");
  }
  {  // Before the first link verdict after boot, power off still goes out without a status.
    Unit u = running();
    H::CommandTracker t;
    Rig sink(&u);
    t.set_sink(&sink);
    CHECK(t.send_user_power_off(1000) && sink.sends == 1, "off is sent before the first status frame");
    H::AcCommand wanted = t.cmd();
    CHECK(!t.send_user_command(wanted, H::CONFIRM_MODE, false, 1000), "a combined frame is not");
    // Eco and turbo ride the combined frame. Taken here, the switch would show on and the frame
    // would then not be sent.
    CHECK(!t.enqueue_special({H::SPECIAL_OP_FEATURE, H::FEATURE_ECO}, 1000),
          "eco before the first status frame is refused");
    CHECK(!t.request_preset(H::PRESET_ECO, 1000), "and so is a preset that needs it");
    t.loop_pass(false, nullptr, 1100);
    CHECK(t.special_queued() == 0 && !t.special_busy() && t.failed_commands() == 0 && sink.sends == 1,
          "nothing is queued, nothing is sent and nothing counts as failed");
    // Quiet has a frame of its own, which needs no status: it goes out as before.
    CHECK(t.enqueue_special({H::SPECIAL_OP_MUTE, 1}, 1100), "quiet is still taken");
    t.loop_pass(false, nullptr, 1200);
    CHECK(sink.sends == 2, "and sent");
  }
  {  // The pacing does not come back when the 32-bit clock does.
    Unit u = running();
    Rig h(&u);
    h.user_special({H::SPECIAL_OP_MUTE, 1});
    h.run(20000);
    CHECK(u.v.special.mute && !h.busy(), "quiet on, confirmed, and the 10 s pacing has run out");
    h.now += 0xFFFFFFFFu - 20000u + 1u + 1000u;  // 49.7 days later: the clock reads 1 s after that write
    u.special_seen = false;                      // the unit's own debounce is long over
    size_t before = u.heard.size();
    h.user_special({H::SPECIAL_OP_MUTE, 0});
    h.run(100);
    CHECK(u.heard.size() == before + 1, "the next write goes out at once, not after another 9 s");
    // Unanswered, the frame's end is what the pacing counts from: the unit may still have heard it.
    Unit v = running();
    Rig g(&v);
    g.wire_ms = 100;
    g.answered = false;
    g.user_special({H::SPECIAL_OP_MUTE, 1});
    g.run(100);
    g.user_special({H::SPECIAL_OP_SLEEP, 2});
    g.run(30000);
    CHECK(v.heard.size() >= 2 && v.heard[1].t - v.heard[0].t >= H::SPECIAL_SETTLE_MS + 100,
          "after an unanswered frame the next write waits 10 s from the frame's end (%u ms)",
          v.heard.size() >= 2 ? (unsigned) (v.heard[1].t - v.heard[0].t) : 0);
  }
  {  // A sleep profile write that is lost is sent again, from a unit that already had a profile.
    Unit u = running();
    u.v.special.sleep = 1;
    Rig h(&u);
    u.lose = 1;
    h.user_special({H::SPECIAL_OP_SLEEP, 3});
    h.run(1500);
    CHECK(h.busy(), "sleep 3 sent and lost");
    h.run(30000);
    CHECK(u.v.special.sleep == 3 && h.retries() == 1,
          "a lost sleep write is sent again (sleep never yields: the unit moves it itself)");
  }
  {  // Power on, alone: the re-send is the literal power-on frame.
    Unit u;
    u.v = view(false, H::MODE_COOL, 24, 0x01);
    u.one_frame_power = false;
    Rig h(&u);
    H::CommandIntent on;
    on.fields = on.known = H::CONFIRM_POWER;
    on.want.power_on = true;
    CHECK(H::resend_frames(on, H::CONFIRM_POWER) == H::RESEND_POWER_ON_ALONE,
          "nothing but power asked: power-on alone");
    // An op of no known kind is never sent and is counted, not tracked.
    h.t.enqueue_special({(H::SpecialOpKind) 9, 1}, h.now);
    h.run(200);
    CHECK(h.sends == 0 && h.failed() == 1 && !h.busy(), "an unknown special op: no frame, one failure");
  }
  {  // A preset row past the table is refused before anything looks it up.
    Unit u = running();
    u.v.special.eco = true;
    Rig h(&u);
    h.user_special({H::SPECIAL_OP_MUTE, 1});
    CHECK(!h.user_preset((uint8_t) H::PRESET_COUNT) && !h.user_preset(255), "refused");
    CHECK(h.t.special_queued() == 1 && h.preset_events == 0, "the queue is left alone and no preset is announced");
    CHECK(h.user_preset(H::PRESET_NONE) && h.preset_events == 1, "a real row is planned and announced once");
  }
  {  // A user command the bus does not queue changes nothing.
    Unit u = running();
    Rig h(&u);
    h.refuse = 1;
    h.want().setpoint = 26;
    h.want().mode = H::MODE_HEAT;
    CHECK(!h.user(H::CONFIRM_SETPOINT | H::CONFIRM_MODE, false), "the caller is told the frame was not queued");
    CHECK(h.t.cmd().setpoint == 24 && h.t.cmd().mode == H::MODE_COOL, "the shadow keeps what the unit reports");
    CHECK(!h.t.main_pending().active && !h.holdoff(), "nothing is tracked and no hold-off starts");
    h.user_special({H::SPECIAL_OP_FEATURE, H::FEATURE_ECO});  // the next frame built from the shadow
    h.run(20000);
    CHECK(u.v.special.eco && u.v.setpoint_c == 24 && u.v.mode == H::MODE_COOL && h.failed() == 0 && h.retries() == 0,
          "and the refused values never reach the unit");
    h.refuse = 1;
    CHECK(!h.user_off() && !h.t.main_pending().active && h.t.power_expected(), "the same for power off");
  }
  {  // A special-mode write the bus does not queue is not taken for sent.
    Unit u = running();
    Rig h(&u);
    h.user_special({H::SPECIAL_OP_FEATURE, H::FEATURE_ECO});
    h.refuse = 1;
    h.run(1000);
    CHECK(u.heard.empty() && !h.t.projected_special().eco && !h.busy(), "the unit is not expected to go to eco");
    CHECK(h.failed() == 1 && h.retries() == 0, "it is counted as a failed command");
    h.user_special({H::SPECIAL_OP_MUTE, 1});
    h.run(1000);
    CHECK(u.heard.size() == 1 && u.heard[0].kind == F_MUTE,
          "and the next write does not wait out a pacing it never used");
    h.run(20000);
    CHECK(u.v.special.mute && !u.v.special.eco && h.shown.special.mute && h.failed() == 1, "which lands");
  }
  {  // Writes that undo each other before they are sent merge: no 10 s wait per toggle.
    Unit u = running();
    Rig h(&u);
    h.user_special({H::SPECIAL_OP_MUTE, 1});
    h.run(100);  // sent, and now pending: nothing else drains
    bool taken = true;
    for (int i = 0; i < 5; i++)  // the eco switch flipped five times, ending on
      taken = taken &&
              h.user_special({H::SPECIAL_OP_FEATURE, (uint8_t) (i % 2 == 0 ? H::FEATURE_ECO : H::FEATURE_ECO_OFF)});
    for (uint8_t profile = 1; profile <= 3; profile++)  // and the sleep select moved three times
      taken = taken && h.user_special({H::SPECIAL_OP_SLEEP, profile});
    CHECK(taken, "every request is taken");
    CHECK(h.t.special_queued() == 2, "eight requests are two writes (%zu queued)", h.t.special_queued());
    h.run(40000);
    CHECK(u.heard.size() == 3 && !h.busy() && h.failed() == 0, "three frames and done inside 40 s (%zu frames)",
          u.heard.size());
    CHECK(u.v.special.eco && u.v.special.sleep == 3, "the unit is where the last requests put it");
  }
}

int main() {
  printf("== ESPHome confirm and retry, power and mode in one frame ==\n");
  test_resend_rule();
  test_reply_verdict();
  test_one_frame_power();
  test_intent();
  test_expected_fields();
  test_decision();
  test_supersede();
  test_special_plan();
  test_scenarios();
  printf("  %d checks, %d failed\n", g_checks, g_fail);
  printf(g_fail ? "== CONFIRM AND RETRY FAILED ==\n" : "== CONFIRM AND RETRY OK ==\n");
  return g_fail ? 1 : 0;
}
