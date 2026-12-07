/*
 * BedroomData.h — parse STM32 UART line, convert units, validity, draft score
 * Pure C++ (testable on PC).
 *
 * Accepts either format on one line (keys are case-insensitive):
 *   T:27.0,H:65,L:1830,S:520,N:3
 *   {"humidity":65,"light":1830,"sound":520,"temp":27.0}
 *
 * Key aliases
 *   humidity  : H, hum, humidity, humidityPct, rh          (%RH, valid 0..100)
 *   temp      : T, temp, temperature, temperatureC          (extra, not in rules)
 *   light raw : L, light, ldr, lightRaw                     (ADC 0..4095 -> index 0..100)
 *   light idx : lightIndex, lightPct                        (already 0..100)
 *   sound raw : S, sound, soundRaw, soundP2P                (ADC p2p 0..4095 -> index 0..100)
 *   sound idx : soundIndex                                  (already 0..100)
 *   noise cnt : N, noise, noiseCount                        (extra)
 * A missing key or an out-of-range value makes that sensor invalid.
 * STM32 sends H:-1 / T:-99 when DHT11 fails -> humidity invalid.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>

namespace bedroom {

// ---- calibration (adjust after testing with the real sensors) ----
struct CalibConfig {
  float lightRawDark   = 4095;  // ADC value when fully covered
  float lightRawBright = 0;     // ADC value under bright light
  float soundP2PQuiet  = 0;     // p2p in a quiet room  -> index 0
  float soundP2PLoud   = 2000;  // p2p of a loud clap   -> index 100
};

struct Reading {
  bool  hasH = false, hasT = false, hasL = false, hasS = false, hasN = false;
  bool  lDirect = false, sDirect = false;
  float h = 0, t = 0, l = 0, s = 0, n = 0;
};

struct RoomData {
  float humidityPct = 0;  bool humidityValid = false;
  float lightIndex  = 0;  bool lightValid    = false;
  float soundIndex  = 0;  bool soundValid    = false;
  float temperatureC = 0; bool temperatureValid = false;
  long  noiseCount  = 0;
  int   score = 0;        bool scoreValid    = false;
  const char *roomStatus = "unknown";   // good | improve | poor | unknown
  const char *advice     = "ประเมินไม่ได้: ข้อมูลไม่ครบ";
};

static inline bool keyIs(const char *k, const char *a) {
  while (*k && *a) { if (tolower((unsigned char)*k) != tolower((unsigned char)*a)) return false; k++; a++; }
  return *k == 0 && *a == 0;
}
static inline bool keyIn(const char *k, const char *const *list) {
  for (int i = 0; list[i]; i++) if (keyIs(k, list[i])) return true;
  return false;
}

// returns true if at least one known key was found
static inline bool parseLine(const char *line, Reading &r) {
  static const char *const H[]  = {"h", "hum", "humidity", "humiditypct", "rh", nullptr};
  static const char *const T[]  = {"t", "temp", "temperature", "temperaturec", nullptr};
  static const char *const L[]  = {"l", "light", "ldr", "lightraw", nullptr};
  static const char *const LI[] = {"lightindex", "lightpct", nullptr};
  static const char *const S[]  = {"s", "sound", "soundraw", "soundp2p", nullptr};
  static const char *const SI[] = {"soundindex", nullptr};
  static const char *const N[]  = {"n", "noise", "noisecount", nullptr};
  r = Reading();
  bool any = false;
  const char *c = line;
  while (*c) {
    if (!(isalpha((unsigned char)*c) || *c == '_')) { c++; continue; }
    char key[24]; size_t k = 0;
    while ((isalnum((unsigned char)*c) || *c == '_')) { if (k < sizeof(key) - 1) key[k++] = *c; c++; }
    key[k] = 0;
    while (*c == '"' || *c == ' ') c++;
    if (*c != ':' && *c != '=') continue;
    c++;
    while (*c == '"' || *c == ' ') c++;
    char *end; float v = strtof(c, &end);
    if (end == c) continue;
    c = end;
    if (keyIn(key, H))       { r.hasH = true; r.h = v; any = true; }
    else if (keyIn(key, T))  { r.hasT = true; r.t = v; any = true; }
    else if (keyIn(key, L))  { r.hasL = true; r.l = v; r.lDirect = false; any = true; }
    else if (keyIn(key, LI)) { r.hasL = true; r.l = v; r.lDirect = true;  any = true; }
    else if (keyIn(key, S))  { r.hasS = true; r.s = v; r.sDirect = false; any = true; }
    else if (keyIn(key, SI)) { r.hasS = true; r.s = v; r.sDirect = true;  any = true; }
    else if (keyIn(key, N))  { r.hasN = true; r.n = v; any = true; }
  }
  return any;
}

static inline float clamp100(float v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }

// thresholds used by the draft score — keep equal to AlertConfig
struct ScoreConfig {
  float humLow = 40, humHigh = 60;
  float lightMax = 20;   // lightIndex
  float soundMax = 30;   // soundIndex
};

static inline RoomData buildRoomData(const Reading &r, bool fresh,
                                     const CalibConfig &cal = CalibConfig(),
                                     const ScoreConfig &sc = ScoreConfig()) {
  RoomData d;
  // humidity
  d.humidityValid = fresh && r.hasH && r.h >= 0 && r.h <= 100;
  d.humidityPct = d.humidityValid ? r.h : 0;
  // temperature (extra)
  d.temperatureValid = fresh && r.hasT && r.t > -40 && r.t < 85;
  d.temperatureC = d.temperatureValid ? r.t : 0;
  // light
  if (r.hasL && r.lDirect) {
    d.lightValid = fresh && r.l >= 0 && r.l <= 100;
    d.lightIndex = d.lightValid ? r.l : 0;
  } else {
    d.lightValid = fresh && r.hasL && r.l >= 0 && r.l <= 4095;
    float span = cal.lightRawBright - cal.lightRawDark;
    d.lightIndex = d.lightValid && span != 0 ? clamp100((r.l - cal.lightRawDark) * 100.0f / span) : 0;
  }
  // sound
  if (r.hasS && r.sDirect) {
    d.soundValid = fresh && r.s >= 0 && r.s <= 100;
    d.soundIndex = d.soundValid ? r.s : 0;
  } else {
    d.soundValid = fresh && r.hasS && r.s >= 0 && r.s <= 4095;
    float span = cal.soundP2PLoud - cal.soundP2PQuiet;
    d.soundIndex = d.soundValid && span > 0 ? clamp100((r.s - cal.soundP2PQuiet) * 100.0f / span) : 0;
  }
  d.noiseCount = r.hasN ? (long)r.n : 0;

  // ---- DRAFT score v1 (person 1 owns the final formula) ----
  d.scoreValid = d.humidityValid && d.lightValid && d.soundValid;
  if (!d.scoreValid) {
    d.score = 0; d.roomStatus = "unknown";
    d.advice = "ประเมินไม่ได้: ข้อมูลไม่ครบ";
    return d;
  }
  float pen = 0, worst = 0; int worstIdx = -1;
  float ph = 0;
  if (d.humidityPct > sc.humHigh) ph = (d.humidityPct - sc.humHigh) * 2;
  if (d.humidityPct < sc.humLow)  ph = (sc.humLow - d.humidityPct) * 2;
  if (ph > 40) ph = 40;
  float pl = d.lightIndex > sc.lightMax ? (d.lightIndex - sc.lightMax) : 0; if (pl > 30) pl = 30;
  float ps = d.soundIndex > sc.soundMax ? (d.soundIndex - sc.soundMax) : 0; if (ps > 30) ps = 30;
  const float p[3] = {ph, pl, ps};
  for (int i = 0; i < 3; i++) { pen += p[i]; if (p[i] > worst) { worst = p[i]; worstIdx = i; } }
  d.score = (int)(100 - pen + 0.5f);
  if (d.score < 0) d.score = 0;
  d.roomStatus = d.score >= 80 ? "good" : (d.score >= 50 ? "improve" : "poor");
  if (worstIdx < 0) d.advice = "สภาพห้องอยู่ในเกณฑ์";
  else if (worstIdx == 0) d.advice = d.humidityPct > sc.humHigh ? "ความชื้นสูง ควรระบายอากาศ"
                                                                 : "ความชื้นต่ำ ห้องแห้งเกินไป";
  else if (worstIdx == 1) d.advice = "แสงมาก ควรลดไฟหรือปิดม่าน";
  else d.advice = "เสียงดัง ตรวจแหล่งเสียง";
  return d;
}

}  // namespace bedroom
