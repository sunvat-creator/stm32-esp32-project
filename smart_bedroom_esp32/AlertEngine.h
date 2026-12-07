/*
 * AlertEngine.h  —  Smart Bedroom: LINE alert rules (person 2)
 * ------------------------------------------------------------------
 * Pure C++ (no Arduino dependency) so it runs on ESP32 and can be
 * unit-tested on a PC.  Person 1 calls update() once per sample
 * (every ~5 s) and copies 3 outputs into the Shadow payload:
 *
 *   alertState   : "normal" | "warning" | "sensor_error"   (live status)
 *   alertEventId : "<bootId>-<n>"  changes ONLY when a LINE message
 *                  should be sent -> NETPIE Trigger fires on change
 *   alertMsg     : text for LINE (newline = literal "\n", see below)
 *
 * Rules (start values for testing, NOT health standards):
 *   humidity  > 60 %  for 60 s   -> HUM_HIGH   (clear when <= 58 % for 30 s)
 *   humidity  < 40 %  for 60 s   -> HUM_LOW    (clear when >= 42 % for 30 s)
 *   light     > 10 lux for 30 s  -> LIGHT      (only while trackingActive)
 *   soundIndex > 30   for 10 s   -> SOUND      (clear when <= 25 for 30 s)
 *   a sensor invalid 3 samples in a row -> SENSOR (clear after 3 valid)
 *
 * Anti-spam:
 *   - one message when a factor becomes active (several at once = 1 msg)
 *   - no message on every sample while still abnormal
 *   - reminder after cooldown (10 min) if still abnormal
 *   - one "back to normal" message when ALL factors are clear
 *   - at least minGap (60 s) between any two messages
 *   - invalid values never start/confirm/clear a condition; timers restart
 *     after reboot because all state lives in RAM
 */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

namespace bedroom {

enum Factor : uint8_t { F_HUM_HIGH = 0, F_HUM_LOW, F_LIGHT, F_SOUND, F_SENSOR, F_COUNT };
enum EventType : uint8_t { EV_NONE = 0, EV_ALERT, EV_REMINDER, EV_RECOVERY };

struct AlertConfig {
  // start (on) and clear (off) thresholds -> hysteresis
  float humHighOn = 60.0f, humHighOff = 58.0f;
  float humLowOn  = 40.0f, humLowOff  = 42.0f;
  float lightOn   = 10.0f, lightOff   = 8.0f;
  float soundOn   = 30.0f, soundOff   = 25.0f;
  // how long a condition must last before alerting
  uint32_t humOnMs   = 60000;
  uint32_t lightOnMs = 30000;
  uint32_t soundOnMs = 10000;
  // how long values must stay inside the clear threshold before "normal"
  uint32_t recoverMs = 30000;
  // sensor error: consecutive invalid / valid samples
  uint8_t sensorFailCount = 3;
  uint8_t sensorOkCount   = 3;
  // message pacing
  uint32_t cooldownMs = 10UL * 60UL * 1000UL;  // reminder while still abnormal
  uint32_t minGapMs   = 60000;                 // minimum gap between messages
  // newline used inside alertMsg. "\\n" (backslash + n) keeps the
  // NETPIE Event Hook JSON body valid. Use " | " if LINE shows "\n".
  const char *newline = "\\n";
  // how light values are shown in the message ("%.0f lux" or "%.0f/100")
  const char *lightFmt = "%.0f lux";
};

struct AlertInput {
  float humidityPct; bool humidityValid;
  float lightLux;    bool lightValid;
  float soundIndex;  bool soundValid;
  bool  trackingActive;      // light rule applies only while tracking (true = always)
};

struct AlertOutput {
  const char *alertState;    // "normal" | "warning" | "sensor_error"
  const char *alertEventId;  // copy into Shadow every sample
  const char *alertMsg;      // text of the latest event (keep sending it)
  bool        newEvent;      // true on the sample where alertEventId changed
  EventType   type;          // type of the latest event
};

class AlertEngine {
public:
  void begin(const char *deviceId, const char *bootId, const AlertConfig &cfg = AlertConfig()) {
    cfg_ = cfg;
    in_ = AlertInput();
    for (int i = 0; i < F_COUNT; i++) f_[i] = FactorState();
    for (int i = 0; i < 3; i++) { badRun_[i] = 0; okRun_[i] = 0; }
    sensorErr_ = false; announced_ = 0; hasEvent_ = false;
    lastEventMs_ = 0; eventSeq_ = 0;
    snprintf(deviceId_, sizeof(deviceId_), "%s", deviceId);
    snprintf(bootId_, sizeof(bootId_), "%s", bootId);
    snprintf(eventId_, sizeof(eventId_), "%s-0", bootId_);
    snprintf(msg_, sizeof(msg_), "ยังไม่มีการแจ้งเตือน");
    lastType_ = EV_NONE;
  }

  AlertOutput update(const AlertInput &in, uint32_t nowMs) {
    in_ = in;
    stepSensorError(in);
    stepThreshold(f_[F_HUM_HIGH], in.humidityValid, in.humidityPct > cfg_.humHighOn,
                  in.humidityPct <= cfg_.humHighOff, cfg_.humOnMs, nowMs);
    stepThreshold(f_[F_HUM_LOW], in.humidityValid, in.humidityPct < cfg_.humLowOn,
                  in.humidityPct >= cfg_.humLowOff, cfg_.humOnMs, nowMs);
    if (in.trackingActive) {
      stepThreshold(f_[F_LIGHT], in.lightValid, in.lightLux > cfg_.lightOn,
                    in.lightLux <= cfg_.lightOff, cfg_.lightOnMs, nowMs);
    } else {
      f_[F_LIGHT] = FactorState();   // outside tracking window: light rule off
    }
    stepThreshold(f_[F_SOUND], in.soundValid, in.soundIndex > cfg_.soundOn,
                  in.soundIndex <= cfg_.soundOff, cfg_.soundOnMs, nowMs);
    // a sensor in error cannot keep its condition alive: the problem becomes "sensor error"
    if (badRun_[0] >= cfg_.sensorFailCount) { f_[F_HUM_HIGH] = FactorState(); f_[F_HUM_LOW] = FactorState(); }
    if (badRun_[1] >= cfg_.sensorFailCount) f_[F_LIGHT] = FactorState();
    if (badRun_[2] >= cfg_.sensorFailCount) f_[F_SOUND] = FactorState();
    if (sensorErr_ && !f_[F_SENSOR].active) { f_[F_SENSOR].active = true; f_[F_SENSOR].since = nowMs; }
    if (!sensorErr_) f_[F_SENSOR].active = false;

    uint8_t activeSet = 0;
    for (int i = 0; i < F_COUNT; i++) if (f_[i].active) activeSet |= (1u << i);

    // ---- decide whether a LINE message is due ----
    EventType want = EV_NONE;
    if (activeSet & ~announced_)                 want = EV_ALERT;     // new problem
    else if (activeSet == 0 && announced_ != 0)  want = EV_RECOVERY;  // all clear
    else if (activeSet != 0 && hasEvent_ && (nowMs - lastEventMs_) >= cfg_.cooldownMs)
                                                 want = EV_REMINDER;  // still bad
    else if ((activeSet & announced_) != announced_)
      announced_ = activeSet;   // partial clear: stay quiet, but allow re-alert later

    bool emitted = false;
    if (want != EV_NONE && (!hasEvent_ || (nowMs - lastEventMs_) >= cfg_.minGapMs)) {
      eventSeq_++;
      snprintf(eventId_, sizeof(eventId_), "%s-%lu", bootId_, (unsigned long)eventSeq_);
      announced_ = activeSet;
      lastEventMs_ = nowMs;
      hasEvent_ = true;
      lastType_ = want;
      buildMessage(want, activeSet, nowMs);
      emitted = true;
    }

    AlertOutput out;
    out.alertState   = f_[F_SENSOR].active ? "sensor_error" : (activeSet ? "warning" : "normal");
    out.alertEventId = eventId_;
    out.alertMsg     = msg_;
    out.newEvent     = emitted;
    out.type         = lastType_;
    return out;
  }

  // Same message with real newlines, for Serial Monitor / debugging
  void printableMessage(char *dst, size_t n) const {
    size_t j = 0; const char *nl = cfg_.newline; size_t nlLen = strlen(nl);
    for (size_t i = 0; msg_[i] && j + 1 < n; ) {
      if (nlLen && strncmp(&msg_[i], nl, nlLen) == 0) { dst[j++] = '\n'; i += nlLen; }
      else dst[j++] = msg_[i++];
    }
    dst[j] = 0;
  }

private:
  struct FactorState {
    bool active = false;
    bool pending = false;  uint32_t since = 0;       // abnormal since
    bool clearing = false; uint32_t clearSince = 0;  // back inside threshold since
  };

  void stepThreshold(FactorState &f, bool valid, bool beyondOn, bool withinOff,
                     uint32_t onMs, uint32_t now) {
    if (!valid) {               // no evidence: keep an active alert, restart timers
      if (!f.active) f.pending = false;
      f.clearing = false;
      return;
    }
    if (!f.active) {
      if (beyondOn) {
        if (!f.pending) { f.pending = true; f.since = now; }
        if (now - f.since >= onMs) { f.active = true; f.clearing = false; }
      } else {
        f.pending = false;
      }
    } else {
      if (withinOff) {
        if (!f.clearing) { f.clearing = true; f.clearSince = now; }
        if (now - f.clearSince >= cfg_.recoverMs) { f = FactorState(); }
      } else {
        f.clearing = false;
      }
    }
  }

  void stepSensorError(const AlertInput &in) {
    const bool v[3] = { in.humidityValid, in.lightValid, in.soundValid };
    for (int i = 0; i < 3; i++) {
      if (v[i]) { if (okRun_[i] < 255) okRun_[i]++; badRun_[i] = 0; }
      else      { if (badRun_[i] < 255) badRun_[i]++; okRun_[i] = 0; }
    }
    bool anyBad = false, allOk = true;
    for (int i = 0; i < 3; i++) {
      if (badRun_[i] >= cfg_.sensorFailCount) anyBad = true;
      if (okRun_[i] < cfg_.sensorOkCount) allOk = false;
    }
    if (anyBad) sensorErr_ = true;
    else if (allOk) sensorErr_ = false;
  }

  // ---------- message text ----------
  void add(const char *fmt, ...) {
    size_t len = strlen(msg_);
    if (len + 1 >= sizeof(msg_)) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(msg_ + len, sizeof(msg_) - len, fmt, ap);
    va_end(ap);
  }
  void nl() { add("%s", cfg_.newline); }

  static void fmtDuration(char *b, size_t n, uint32_t ms) {
    uint32_t s = ms / 1000;
    if (s < 60) snprintf(b, n, "%lu วินาที", (unsigned long)s);
    else        snprintf(b, n, "%lu นาที", (unsigned long)(s / 60));
  }
  void fmtValue(char *b, size_t n, bool valid, float v, const char *unitFmt) const {
    if (!valid) snprintf(b, n, "อ่านไม่ได้");
    else        snprintf(b, n, unitFmt, v);
  }

  void buildMessage(EventType t, uint8_t set, uint32_t now) {
    msg_[0] = 0;
    char hum[48], lux[48], snd[48], dur[48];
    fmtValue(hum, sizeof(hum), in_.humidityValid, in_.humidityPct, "%.0f%%");
    fmtValue(lux, sizeof(lux), in_.lightValid, in_.lightLux, cfg_.lightFmt);
    fmtValue(snd, sizeof(snd), in_.soundValid, in_.soundIndex, "%.0f/100");

    if (t == EV_RECOVERY) {
      add("✅ ห้องนอนกลับสู่ปกติแล้ว"); nl();
      add("ห้อง: %s", deviceId_); nl();
      add("ความชื้น: %s • แสง: %s • เสียงสัมพัทธ์: %s", hum, lux, snd);
      return;
    }

    if (t == EV_REMINDER) add("⏰ ยังผิดปกติต่อเนื่อง: ห้องนอนควรปรับสภาพแวดล้อม");
    else if (set & (1u << F_SENSOR) && set == (1u << F_SENSOR))
                          add("⚠️ แจ้งเตือน: เซนเซอร์ผิดพลาด");
    else                  add("⚠️ แจ้งเตือน: ห้องนอนควรปรับสภาพแวดล้อม");
    nl();
    add("ห้อง: %s", deviceId_); nl();

    if (set & (1u << F_HUM_HIGH)) { fmtDuration(dur, sizeof(dur), now - f_[F_HUM_HIGH].since);
      add("ความชื้น: %s — สูงต่อเนื่อง %s", hum, dur); nl(); }
    if (set & (1u << F_HUM_LOW))  { fmtDuration(dur, sizeof(dur), now - f_[F_HUM_LOW].since);
      add("ความชื้น: %s — ต่ำต่อเนื่อง %s", hum, dur); nl(); }
    if (set & (1u << F_LIGHT))    { fmtDuration(dur, sizeof(dur), now - f_[F_LIGHT].since);
      add("แสง: %s — สว่างต่อเนื่อง %s", lux, dur); nl(); }
    if (set & (1u << F_SOUND))    { fmtDuration(dur, sizeof(dur), now - f_[F_SOUND].since);
      add("เสียงสัมพัทธ์: %s — ดังต่อเนื่อง %s", snd, dur); nl(); }
    if (set & (1u << F_SENSOR)) {
      add("อ่านไม่ได้:");
      if (badRun_[0] >= cfg_.sensorFailCount || !in_.humidityValid) add(" ความชื้น");
      if (badRun_[1] >= cfg_.sensorFailCount || !in_.lightValid)    add(" แสง");
      if (badRun_[2] >= cfg_.sensorFailCount || !in_.soundValid)    add(" เสียง");
      nl();
    }

    // values that are not part of an alert line
    bool humShown = set & ((1u << F_HUM_HIGH) | (1u << F_HUM_LOW));
    bool luxShown = set & (1u << F_LIGHT);
    bool sndShown = set & (1u << F_SOUND);
    if (!humShown || !luxShown || !sndShown) {
      bool first = true;
      if (!humShown) { add("ความชื้น: %s", hum); first = false; }
      if (!luxShown) { add("%sแสง: %s", first ? "" : " • ", lux); first = false; }
      if (!sndShown) { add("%sเสียงสัมพัทธ์: %s", first ? "" : " • ", snd); }
      nl();
    }

    add("แนะนำ:");
    if (set & (1u << F_HUM_HIGH)) { nl(); add("- ตรวจแหล่งความชื้นและการระบายอากาศ"); }
    if (set & (1u << F_HUM_LOW))  { nl(); add("- ตรวจสภาพความแห้งของห้อง"); }
    if (set & (1u << F_LIGHT))    { nl(); add("- ลดไฟหรือปิดม่าน"); }
    if (set & (1u << F_SOUND))    { nl(); add("- ตรวจแหล่งเสียง"); }
    if (set & (1u << F_SENSOR))   { nl(); add("- ตรวจสายและเซนเซอร์"); }
  }

  AlertConfig cfg_;
  AlertInput  in_;
  FactorState f_[F_COUNT];
  uint8_t  badRun_[3], okRun_[3];
  bool     sensorErr_;
  uint8_t  announced_;       // factors already told to the user
  bool     hasEvent_;
  uint32_t lastEventMs_;
  uint32_t eventSeq_;
  EventType lastType_;
  char deviceId_[24], bootId_[24], eventId_[48];
  char msg_[1024];
};

}  // namespace bedroom
