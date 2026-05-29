// ============================================================
//  ESP32-C3 SuperMini — WiFi Alarm Clock
//  Hardware:
//    - Active Buzzer    → GPIO 5
//    - CZN-15E bare mic → GPIO 2 (analog, voltage divider)
//
//  Architecture:
//    - Static HTML/CSS/JS served once from PROGMEM
//    - All data via JSON API — no page rebuilds
//    - Saves respond instantly, NVS writes happen after flush
//
//  Tools:
//    Board:           ESP32C3 Dev Module
//    USB CDC On Boot: Enabled
//    Flash Mode:      DIO
//    Flash Size:      4MB
//    Upload Speed:    115200
// ============================================================

#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <time.h>

// Forward declarations
int  jsonInt (const String& json, const char* key);
bool jsonBool(const String& json, const char* key);

// ── WiFi ─────────────────────────────────────────────────
const char* STA_SSID = "SRT";
const char* STA_PASS = "itsmeali19811980";
const char* AP_SSID  = "AlarmClock";
const char* AP_PASS  = "";

// ── NTP ──────────────────────────────────────────────────
const char* NTP_SERVER = "pool.ntp.org";
const long  GMT_OFFSET = 10800;
const int   DST_OFFSET = 0;

// ── Pins ─────────────────────────────────────────────────
#define BUZZER_PIN  5
#define MIC_PIN     2

// ── Clap detection ───────────────────────────────────────
#define CLAP_THRESHOLD    2750
#define CLAP_WINDOW_MS    2000
#define CLAP_COOLDOWN_MS   300
#define CLAPS_DISMISS        3
#define CLAPS_SNOOZE         5

int           clapCount    = 0;
bool          inClapWindow = false;
unsigned long windowStart  = 0;
unsigned long lastClapMs   = 0;

// ── Ringtones ────────────────────────────────────────────
struct BeepStep { int on; int off; };

BeepStep rt0[] = {{80,80},{80,600},{0,0}};
BeepStep rt1[] = {{100,100},{100,500},{0,0}};
BeepStep rt2[] = {{100,100},{100,100},{100,500},{0,0}};
BeepStep rt3[] = {{100,100},{100,100},{100,200},{300,100},{300,100},{300,200},{100,100},{100,100},{100,500},{0,0}};
BeepStep rt4[] = {{50,50},{50,50},{50,50},{50,300},{0,0}};
BeepStep rt5[] = {{500,500},{0,0}};
BeepStep rt6[] = {{400,300},{250,200},{150,150},{80,80},{50,50},{50,400},{0,0}};
BeepStep rt7[] = {{200,100},{400,100},{200,600},{0,0}};

BeepStep* ringtones[]       = {rt0,rt1,rt2,rt3,rt4,rt5,rt6,rt7};
const char* ringtoneNames[] = {
  "Heartbeat","Double Beep","Triple Beep","SOS",
  "Fast Pulse","Slow Pulse","Rising Urgency","Doorbell"
};
#define NUM_RINGTONES 8

int           bStep    = 0;
bool          bInOn    = false;
unsigned long bLastMs  = 0;
int           activeTone = 0;

void startTone(int t) {
  activeTone = constrain(t, 0, NUM_RINGTONES-1);
  bStep = 0; bInOn = true; bLastMs = millis();
  digitalWrite(BUZZER_PIN, HIGH);
}
void runBuzzer() {
  BeepStep cur = ringtones[activeTone][bStep];
  if (cur.on == 0 && cur.off == 0) {
    bStep = 0; bInOn = true; bLastMs = millis();
    digitalWrite(BUZZER_PIN, HIGH); return;
  }
  if (millis() - bLastMs >= (unsigned long)(bInOn ? cur.on : cur.off)) {
    bLastMs = millis();
    if (bInOn) { digitalWrite(BUZZER_PIN, LOW); bInOn = false; }
    else       { bStep++; bInOn = true; digitalWrite(BUZZER_PIN, HIGH); }
  }
}
void stopBuzzer() {
  bStep = 0; bInOn = false; digitalWrite(BUZZER_PIN, LOW);
}

// ── Alarms ───────────────────────────────────────────────
#define MAX_ALARMS 10
struct Alarm {
  uint8_t hour, minute;
  bool    enabled;
  uint8_t snooze;
  uint8_t ringtone;
};
Alarm alarms[MAX_ALARMS];

// ── Sleep schedule ────────────────────────────────────────
struct Schedule {
  uint8_t sleepHour, sleepMinute;
  bool    sleepEnabled;
  uint8_t sleepRingtone;
  uint8_t wakeHour, wakeMinute;
  bool    wakeEnabled;
  uint8_t wakeRingtone;
};
Schedule schedule;

Preferences prefs;

// ── Runtime ──────────────────────────────────────────────
bool    timeSynced   = false;
bool    isRinging    = false;
int     ringIdx      = -1;
bool    isSnoozed    = false;
uint8_t snoozeHour   = 0, snoozeMinute = 0;
uint8_t curHour = 0, curMin = 0, curSec = 0;

// ── Deferred save flags ───────────────────────────────────
bool          pendingSaveAlarms   = false;
bool          pendingSaveSchedule = false;
unsigned long saveAfterMs         = 0;

void updateTime() {
  struct tm t;
  if (getLocalTime(&t, 10)) {
    curHour = t.tm_hour; curMin = t.tm_min; curSec = t.tm_sec;
  }
}

// ── Dismiss / Snooze ──────────────────────────────────────
void doDismiss() {
  isRinging = false; isSnoozed = false; ringIdx = -1;
  clapCount = 0; inClapWindow = false; stopBuzzer();
}
void doSnooze() {
  if (ringIdx < 0 || alarms[ringIdx].snooze == 0) return;
  isSnoozed = true; isRinging = false;
  int sm = curMin + alarms[ringIdx].snooze;
  snoozeHour = (curHour + sm/60) % 24; snoozeMinute = sm % 60;
  stopBuzzer();
}

// ── Clap detection ────────────────────────────────────────
void pollMic() {
  if (!isRinging) return;
  int val = analogRead(MIC_PIN);
  unsigned long now = millis();
  if (val > CLAP_THRESHOLD && now - lastClapMs > CLAP_COOLDOWN_MS) {
    lastClapMs = now; clapCount++;
    if (!inClapWindow) { inClapWindow = true; windowStart = now; }
  }
  if (inClapWindow && now - windowStart > CLAP_WINDOW_MS) {
    if      (clapCount == CLAPS_DISMISS) doDismiss();
    else if (clapCount == CLAPS_SNOOZE)  doSnooze();
    clapCount = 0; inClapWindow = false;
  }
}

// ── NVS ──────────────────────────────────────────────────
void saveAlarms() {
  prefs.begin("alarms", false);
  char key[4];
  for (int i = 0; i < MAX_ALARMS; i++) {
    snprintf(key, sizeof(key), "a%d", i);
    uint32_t v = ((uint32_t)alarms[i].hour     << 24)
               | ((uint32_t)alarms[i].minute   << 16)
               | ((uint32_t)alarms[i].enabled  <<  8)
               | ((uint32_t)alarms[i].snooze   <<  4)
               | ((uint32_t)alarms[i].ringtone);
    prefs.putUInt(key, v);
    yield();
  }
  prefs.end();
  yield();
}
void loadAlarms() {
  prefs.begin("alarms", true);
  char key[4];
  for (int i = 0; i < MAX_ALARMS; i++) {
    snprintf(key, sizeof(key), "a%d", i);
    uint32_t v = prefs.getUInt(key, 0);
    alarms[i].hour     = (v>>24)&0xFF;
    alarms[i].minute   = (v>>16)&0xFF;
    alarms[i].enabled  = (v>> 8)&0x01;
    alarms[i].snooze   = (v>> 4)&0x0F;
    alarms[i].ringtone = (v    )&0x0F;
    if (alarms[i].ringtone >= NUM_RINGTONES) alarms[i].ringtone = 0;
  }
  prefs.end();
}
void saveSchedule() {
  prefs.begin("schedule", false);
  prefs.putUChar("sh",  schedule.sleepHour);    yield();
  prefs.putUChar("sm",  schedule.sleepMinute);  yield();
  prefs.putBool ("se",  schedule.sleepEnabled); yield();
  prefs.putUChar("srt", schedule.sleepRingtone);yield();
  prefs.putUChar("wh",  schedule.wakeHour);     yield();
  prefs.putUChar("wm",  schedule.wakeMinute);   yield();
  prefs.putBool ("we",  schedule.wakeEnabled);  yield();
  prefs.putUChar("wrt", schedule.wakeRingtone); yield();
  prefs.end(); yield();
}
void loadSchedule() {
  prefs.begin("schedule", true);
  schedule.sleepHour     = prefs.getUChar("sh",  23);
  schedule.sleepMinute   = prefs.getUChar("sm",   0);
  schedule.sleepEnabled  = prefs.getBool ("se", false);
  schedule.sleepRingtone = prefs.getUChar("srt",  5);
  schedule.wakeHour      = prefs.getUChar("wh",   7);
  schedule.wakeMinute    = prefs.getUChar("wm",   0);
  schedule.wakeEnabled   = prefs.getBool ("we", false);
  schedule.wakeRingtone  = prefs.getUChar("wrt",  0);
  prefs.end();
}

// ── Alarm check ───────────────────────────────────────────
void checkAlarms() {
  if (isRinging) return;
  if (isSnoozed && curHour==snoozeHour && curMin==snoozeMinute && curSec==0) {
    isSnoozed=false; isRinging=true;
    startTone(alarms[ringIdx].ringtone); return;
  }
  if (schedule.sleepEnabled && schedule.sleepHour==curHour && schedule.sleepMinute==curMin && curSec==0) {
    isRinging=true; ringIdx=-1; clapCount=0; inClapWindow=false;
    startTone(schedule.sleepRingtone); return;
  }
  if (schedule.wakeEnabled && schedule.wakeHour==curHour && schedule.wakeMinute==curMin && curSec==0) {
    isRinging=true; ringIdx=-2; clapCount=0; inClapWindow=false;
    startTone(schedule.wakeRingtone); return;
  }
  for (int i=0; i<MAX_ALARMS; i++) {
    if (alarms[i].enabled && alarms[i].hour==curHour && alarms[i].minute==curMin && curSec==0) {
      isRinging=true; ringIdx=i; isSnoozed=false;
      clapCount=0; inClapWindow=false;
      startTone(alarms[i].ringtone); return;
    }
  }
}

// ── WiFi ─────────────────────────────────────────────────
void setupWiFi() {
  WiFi.persistent(false); WiFi.disconnect(true,true); delay(500);
  WiFi.mode(WIFI_AP_STA); delay(200);
  WiFi.softAP(AP_SSID, AP_PASS);
  WiFi.setTxPower(WIFI_POWER_8_5dBm); delay(200);
  WiFi.begin(STA_SSID, STA_PASS);
  int tries=0;
  while (WiFi.status()!=WL_CONNECTED && tries<40) { delay(500); tries++; yield(); }
  if (WiFi.status()==WL_CONNECTED)
    Serial.println("[STA] Connected: "+WiFi.localIP().toString());
  else
    Serial.println("[STA] Failed — portal only");
}

bool syncNTP() {
  if (WiFi.status()!=WL_CONNECTED) return false;
  configTime(GMT_OFFSET, DST_OFFSET, NTP_SERVER);
  struct tm t; int tries=0;
  while (!getLocalTime(&t,100) && tries<20) { delay(500); yield(); tries++; }
  if (getLocalTime(&t,100)) {
    Serial.printf("[NTP] %02d:%02d:%02d\n",t.tm_hour,t.tm_min,t.tm_sec);
    return true;
  }
  return false;
}

// ════════════════════════════════════════════════════════
//  STATIC HTML — stored in flash, served once
//  JS fetches /api/state every 5s and updates DOM
// ════════════════════════════════════════════════════════
const char HTML_PAGE[] PROGMEM = R"=====(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>Clock</title>
<link href="https://fonts.googleapis.com/css2?family=DM+Sans:wght@200;300;400;500;600&display=swap" rel="stylesheet">
<style>
:root{
  --bg:#0a0a0f;--s1:#13131a;--s2:#1c1c26;--s3:#242430;
  --b1:rgba(255,255,255,0.07);--b2:rgba(255,255,255,0.12);
  --t1:#f0f0f5;--t2:#8e8ea0;--t3:#5a5a70;
  --acc:#6e6aff;--acc2:#a78bfa;
  --green:#34c759;--red:#ff453a;
  --sleep:#3d6b8e;--wake:#8e6b3d;
  --r:16px;--rs:10px;
}
*{box-sizing:border-box;margin:0;padding:0;-webkit-tap-highlight-color:transparent}
html{background:var(--bg)}
body{font-family:'DM Sans',sans-serif;background:var(--bg);color:var(--t1);min-height:100vh;padding-bottom:48px}

/* Header */
.hdr{background:linear-gradient(180deg,#0d0d18 0%,var(--bg) 100%);
     padding:52px 24px 32px;text-align:center;position:relative;
     border-bottom:1px solid var(--b1)}
.hdr::before{content:'';position:absolute;inset:0;pointer-events:none;
  background:radial-gradient(ellipse 60% 50% at 50% 0%,rgba(110,106,255,.12) 0%,transparent 70%)}
.clock{font-size:80px;font-weight:200;letter-spacing:-3px;
       font-variant-numeric:tabular-nums;line-height:1;position:relative}
.clock-period{font-size:18px;font-weight:300;color:var(--t3);
              letter-spacing:1px;text-transform:uppercase;margin-left:6px;vertical-align:middle}
.sync-pill{display:inline-flex;align-items:center;gap:6px;margin-top:14px;
           background:var(--s2);border:1px solid var(--b1);border-radius:20px;
           padding:5px 12px;font-size:11px;color:var(--t2);letter-spacing:.5px}
.dot{width:6px;height:6px;border-radius:50%;display:inline-block}
.dot-g{background:var(--green);box-shadow:0 0 6px var(--green)}
.dot-x{background:var(--t3)}

/* Container */
.wrap{max-width:420px;margin:0 auto;padding:24px 16px 0}

/* Section label */
.sec{font-size:11px;font-weight:600;letter-spacing:1.5px;text-transform:uppercase;
     color:var(--t3);margin:28px 0 12px 2px}

/* Cards */
.card{background:var(--s1);border:1px solid var(--b1);border-radius:var(--r);
      overflow:hidden;margin-bottom:10px}
.crow{display:flex;align-items:center;justify-content:space-between;
      padding:15px 18px;border-bottom:1px solid var(--b1)}
.crow:last-child{border-bottom:none}
.crow-label{font-size:15px;color:var(--t1)}
.crow-sub{font-size:12px;color:var(--t3);margin-top:2px}

/* Schedule hero grid */
.sgrid{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:10px}
.scard{border-radius:var(--r);padding:20px 16px;border:1px solid var(--b1);
       position:relative;overflow:hidden;text-align:center}
.scard-sleep{background:linear-gradient(135deg,#0f1f2e,#0a0a14)}
.scard-wake {background:linear-gradient(135deg,#1f180a,#0a0a14)}
.scard-icon{font-size:24px;margin-bottom:8px;display:block}
.scard-title{font-size:11px;font-weight:600;letter-spacing:1px;text-transform:uppercase;color:var(--t3);margin-bottom:6px}
.scard-time{font-size:28px;font-weight:200;letter-spacing:-1px;font-variant-numeric:tabular-nums}
.sbadge{display:inline-block;margin-top:8px;font-size:10px;font-weight:600;
        letter-spacing:.5px;text-transform:uppercase;padding:3px 8px;border-radius:20px}
.bon{background:rgba(52,199,89,.15);color:var(--green);border:1px solid rgba(52,199,89,.2)}
.boff{background:var(--s2);color:var(--t3);border:1px solid var(--b1)}

/* Form elements */
.fl{display:block;font-size:11px;font-weight:600;letter-spacing:1px;
    text-transform:uppercase;color:var(--t3);margin-bottom:7px}
.ti{background:var(--s3);border:1.5px solid var(--b2);border-radius:var(--rs);
    color:var(--t1);font-size:20px;font-weight:300;letter-spacing:2px;
    padding:12px 14px;width:100%;outline:none;text-align:center;
    font-family:'DM Sans',sans-serif;font-variant-numeric:tabular-nums;transition:border .2s}
.ti:focus{border-color:var(--acc)}
.ti::-webkit-calendar-picker-indicator{filter:invert(1) opacity(.3)}
.sel{background:var(--s3);border:1.5px solid var(--b2);border-radius:var(--rs);
     color:var(--t1);font-size:13px;padding:11px 12px;width:100%;
     outline:none;cursor:pointer;font-family:'DM Sans',sans-serif;transition:border .2s}
.sel:focus{border-color:var(--acc)}
.asel{background:var(--s2);border:1.5px solid var(--b2);border-radius:var(--rs);
      color:var(--t1);font-size:14px;padding:13px 40px 13px 16px;width:100%;
      outline:none;cursor:pointer;font-family:'DM Sans',sans-serif;
      appearance:none;
      background-image:url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='12' height='8' viewBox='0 0 12 8'%3E%3Cpath d='M1 1l5 5 5-5' stroke='%23555570' stroke-width='1.5' fill='none' stroke-linecap='round'/%3E%3C/svg%3E");
      background-repeat:no-repeat;background-position:right 14px center}

/* Toggle */
.tog{position:relative;display:inline-block;width:50px;height:30px;flex-shrink:0}
.tog input{opacity:0;width:0;height:0}
.tslider{position:absolute;cursor:pointer;inset:0;background:var(--s3);
         border-radius:30px;border:1px solid var(--b2);transition:.25s}
.tslider:before{position:absolute;content:"";height:22px;width:22px;left:3px;bottom:3px;
                background:#fff;border-radius:50%;transition:.25s;box-shadow:0 1px 4px rgba(0,0,0,.4)}
input:checked+.tslider{background:var(--acc);border-color:var(--acc)}
input:checked+.tslider:before{transform:translateX(20px)}

/* Editor */
.editor{background:var(--s1);border:1px solid var(--b1);border-radius:var(--r);padding:20px;margin-bottom:10px}
.edh{display:flex;justify-content:space-between;align-items:center;margin-bottom:18px}
.edt{font-size:15px;font-weight:500}
.eds{font-size:12px;color:var(--t3)}
.frow{display:flex;gap:12px;margin-bottom:16px}
.f{flex:1}
.pad{padding:18px 18px 0}
.padb{padding:16px 18px 0}
.center{text-align:center}
.mxauto{max-width:180px;margin:0 auto}
.mb10{margin-bottom:10px}
.mb16{margin-bottom:16px}

/* Buttons */
.btn-p{width:100%;padding:15px;background:var(--acc);color:#fff;border:none;
       border-radius:var(--rs);font-size:15px;font-weight:500;cursor:pointer;
       font-family:'DM Sans',sans-serif;transition:opacity .15s,transform .1s;margin-top:4px}
.btn-p:active{opacity:.8;transform:scale(.99)}
.btn-p:disabled{opacity:.4;cursor:default}
.btn-g{width:100%;padding:14px;background:transparent;color:var(--red);
       border:1px solid rgba(255,69,58,.2);border-radius:var(--rs);
       font-size:14px;cursor:pointer;font-family:'DM Sans',sans-serif;
       margin-top:10px;transition:background .15s}
.btn-g:active{background:rgba(255,69,58,.08)}
.btn-s{width:100%;padding:14px;background:var(--s2);color:var(--t2);
       border:1px solid var(--b1);border-radius:var(--rs);font-size:14px;
       cursor:pointer;font-family:'DM Sans',sans-serif;margin-top:10px;transition:background .15s}
.btn-s:active{background:var(--s3)}

/* Toast */
.toast{position:fixed;bottom:28px;left:50%;transform:translateX(-50%) translateY(80px);
       background:var(--s2);border:1px solid var(--b2);border-radius:20px;
       padding:10px 20px;font-size:13px;color:var(--t2);
       transition:transform .3s cubic-bezier(.34,1.56,.64,1),opacity .3s;
       opacity:0;pointer-events:none;white-space:nowrap;z-index:200}
.toast.show{transform:translateX(-50%) translateY(0);opacity:1}

/* Ringing overlay */
.ring-ov{position:fixed;inset:0;z-index:100;background:rgba(10,10,15,.92);
         backdrop-filter:blur(20px);display:flex;align-items:center;
         justify-content:center;animation:fi .3s ease}
@keyframes fi{from{opacity:0}to{opacity:1}}
.ring-modal{width:calc(100% - 40px);max-width:360px;background:var(--s1);
            border:1px solid var(--b2);border-radius:28px;padding:36px 28px 28px;
            text-align:center;animation:su .35s cubic-bezier(.34,1.56,.64,1)}
@keyframes su{from{transform:translateY(40px) scale(.95);opacity:0}to{transform:none;opacity:1}}
.ring-icon{font-size:48px;margin-bottom:16px;display:block;
           animation:ra 1s ease-in-out infinite}
@keyframes ra{0%,100%{transform:rotate(-12deg)}50%{transform:rotate(12deg)}}
.ring-type{font-size:11px;font-weight:600;letter-spacing:2px;text-transform:uppercase;
           color:var(--t3);margin-bottom:8px}
.ring-time{font-size:52px;font-weight:200;letter-spacing:-2px;
           font-variant-numeric:tabular-nums;margin-bottom:4px}
.ring-desc{font-size:13px;color:var(--t3);margin-bottom:10px}
.ring-clap{font-size:11px;color:var(--t3);margin-bottom:28px;
           background:var(--s2);border-radius:8px;padding:8px 14px;
           border:1px solid var(--b1);display:inline-block}
.ring-acts{display:flex;gap:10px}
.r-dis{flex:1;padding:16px;background:var(--s2);color:var(--t1);
       border:1px solid var(--b2);border-radius:14px;font-size:15px;
       font-weight:500;font-family:'DM Sans',sans-serif;cursor:pointer;transition:background .15s}
.r-dis:active{background:var(--s3)}
.r-snz{flex:1;padding:16px;background:var(--acc);color:#fff;border:none;
       border-radius:14px;font-size:15px;font-weight:500;
       font-family:'DM Sans',sans-serif;cursor:pointer;transition:opacity .15s}
.r-snz:active{opacity:.8}
.hidden{display:none}
</style>
</head>
<body>

<!-- Ringing overlay (hidden by default, shown via JS) -->
<div class="ring-ov hidden" id="ringOv">
  <div class="ring-modal">
    <span class="ring-icon" id="ringIcon">⏰</span>
    <div class="ring-type" id="ringType">Alarm</div>
    <div class="ring-time" id="ringTime">00:00</div>
    <div class="ring-desc" id="ringDesc"></div>
    <div class="ring-clap" id="ringClap">👏 ×3 dismiss</div>
    <div class="ring-acts">
      <button class="r-dis" onclick="apiPost('/api/dismiss')">Dismiss</button>
      <button class="r-snz hidden" id="snzBtn" onclick="apiPost('/api/snooze')">Snooze</button>
    </div>
  </div>
</div>

<!-- Toast -->
<div class="toast" id="toast"></div>

<!-- Header -->
<div class="hdr">
  <div class="clock">
    <span id="clockH">--</span><span style="opacity:.3">:</span><span id="clockM">--</span>
    <span class="clock-period" id="clockP">--</span>
  </div>
  <div class="sync-pill">
    <span class="dot" id="syncDot"></span>
    <span id="syncTxt">Checking...</span>
  </div>
</div>

<div class="wrap">

  <!-- ══ SLEEP SCHEDULE ══ -->
  <div class="sec">Sleep Schedule</div>

  <!-- Hero cards -->
  <div class="sgrid">
    <div class="scard scard-sleep">
      <span class="scard-icon">🌙</span>
      <div class="scard-title">Bedtime</div>
      <div class="scard-time" id="sh-disp">--:--</div>
      <div class="sbadge boff" id="sh-badge">Off</div>
    </div>
    <div class="scard scard-wake">
      <span class="scard-icon">☀️</span>
      <div class="scard-title">Wake Up</div>
      <div class="scard-time" id="wh-disp">--:--</div>
      <div class="sbadge boff" id="wh-badge">Off</div>
    </div>
  </div>

  <!-- Schedule editor -->
  <div class="card">
    <!-- Bedtime -->
    <div class="pad center mb16">
      <label class="fl">🌙 &nbsp;Bedtime</label>
      <input class="ti mxauto mb10" style="display:block" type="time" id="sleeptime">
      <select class="sel mxauto" id="sleepringtone"></select>
    </div>
    <div class="crow">
      <span class="crow-label">Enable Bedtime</span>
      <label class="tog"><input type="checkbox" id="sleepenabled"><span class="tslider"></span></label>
    </div>
    <!-- Divider -->
    <div style="height:1px;background:var(--b1);margin:0 18px"></div>
    <!-- Wake -->
    <div class="padb center mb16">
      <label class="fl">☀️ &nbsp;Wake Up</label>
      <input class="ti mxauto mb10" style="display:block" type="time" id="waketime">
      <select class="sel mxauto" id="wakeringtone"></select>
    </div>
    <div class="crow">
      <span class="crow-label">Enable Wake Up</span>
      <label class="tog"><input type="checkbox" id="wakeenabled"><span class="tslider"></span></label>
    </div>
  </div>
  <button class="btn-p" onclick="saveSchedule()">Save Schedule</button>

  <!-- ══ ALARMS ══ -->
  <div class="sec">Alarms</div>

  <!-- Alarm selector -->
  <div class="card" style="padding:14px 16px">
    <label class="fl">Select Alarm</label>
    <select class="asel" id="alarmSel" onchange="loadAlarmEditor(true)"></select>
  </div>

  <!-- Active alarms strip -->
  <div class="card" id="activeStrip"></div>

  <!-- Alarm editor -->
  <div class="editor">
    <div class="edh">
      <div><div class="edt" id="edTitle">Alarm 1</div><div class="eds" id="edSub"></div></div>
      <label class="tog"><input type="checkbox" id="aEnabled"><span class="tslider"></span></label>
    </div>
    <div style="margin-bottom:16px">
      <label class="fl">Time</label>
      <input class="ti" type="time" id="aTime">
    </div>
    <div class="frow">
      <div class="f"><label class="fl">Ringtone</label><select class="sel" id="aRingtone"></select></div>
      <div class="f"><label class="fl">Snooze</label>
        <select class="sel" id="aSnooze">
          <option value="0">Off</option>
          <option value="5">5 min</option>
          <option value="10">10 min</option>
          <option value="15">15 min</option>
        </select>
      </div>
    </div>
  </div>
  <button class="btn-p" onclick="saveAlarm()">Save Alarm</button>
  <button class="btn-g" onclick="disableAll()">Disable All Alarms</button>

</div><!-- end wrap -->

<script>
// ── Ringtone names (must match firmware) ─────────────────
const RT = ["Heartbeat","Double Beep","Triple Beep","SOS",
            "Fast Pulse","Slow Pulse","Rising Urgency","Doorbell"];

// ── State ────────────────────────────────────────────────
let state = {};
let currentAlarm = 0;

// ── Init ─────────────────────────────────────────────────
// Track user interaction — suppress field updates while user is editing
let userActive = false;
let userActiveTimer = null;

function markUserActive() {
  userActive = true;
  clearTimeout(userActiveTimer);
  // Reset after 10 seconds of no interaction
  userActiveTimer = setTimeout(() => { userActive = false; }, 10000);
}

window.onload = () => {
  // Populate ringtone selects
  ['aRingtone','sleepringtone','wakeringtone'].forEach(id => {
    const s = document.getElementById(id);
    RT.forEach((n,i) => s.innerHTML += `<option value="${i}">${n}</option>`);
  });
  // Populate alarm selector
  const as = document.getElementById('alarmSel');
  for (let i=0; i<10; i++) as.innerHTML += `<option value="${i}">Alarm ${i+1}</option>`;

  // Mark user active on any interaction with form fields
  document.querySelectorAll('input, select, button').forEach(el => {
    el.addEventListener('mousedown', markUserActive);
    el.addEventListener('touchstart', markUserActive);
    el.addEventListener('focus', markUserActive);
    el.addEventListener('change', markUserActive);
  });

  fetchState();
  setInterval(fetchState, 5000);
};

// ── Fetch state from ESP32 ───────────────────────────────
function fetchState() {
  fetch('/api/state')
    .then(r => {
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.json();
    })
    .then(s => {
      state = s;
      applyState();
    })
    .catch(e => {
      console.error('fetchState failed:', e);
    });
}

// ── Apply state to DOM ───────────────────────────────────
function applyState() {
  // Clock
  const h = state.hour, m = state.min;
  const h12 = h % 12 || 12;
  document.getElementById('clockH').textContent = String(h12).padStart(2,'0');
  document.getElementById('clockM').textContent = String(m).padStart(2,'0');
  document.getElementById('clockP').textContent = h < 12 ? 'AM' : 'PM';

  // Sync
  const sd = document.getElementById('syncDot');
  sd.className = 'dot ' + (state.synced ? 'dot-g' : 'dot-x');
  document.getElementById('syncTxt').textContent = state.synced ? 'NTP synced' : 'No sync';

  // Schedule hero cards
  document.getElementById('sh-disp').textContent = fmt(state.schedule.sleepHour, state.schedule.sleepMin);
  document.getElementById('wh-disp').textContent = fmt(state.schedule.wakeHour,  state.schedule.wakeMin);
  setBadge('sh-badge', state.schedule.sleepOn);
  setBadge('wh-badge', state.schedule.wakeOn);

  // Only update schedule/alarm fields when user is NOT interacting
  // userActive is set on any input event and cleared after 10 seconds of inactivity
  if (!userActive) {
    document.getElementById('sleeptime').value      = fmt(state.schedule.sleepHour, state.schedule.sleepMin);
    document.getElementById('waketime').value       = fmt(state.schedule.wakeHour,  state.schedule.wakeMin);
    document.getElementById('sleepenabled').checked = state.schedule.sleepOn;
    document.getElementById('wakeenabled').checked  = state.schedule.wakeOn;
    document.getElementById('sleepringtone').value  = state.schedule.sleepRt;
    document.getElementById('wakeringtone').value   = state.schedule.wakeRt;
  }

  // Alarm selector labels
  const as = document.getElementById('alarmSel');
  state.alarms.forEach((a,i) => {
    as.options[i].text = `Alarm ${i+1}  ·  ${fmt(a.hour,a.min)}  —  ${a.on ? 'On' : 'Off'}`;
  });

  // Active alarms strip
  const strip = document.getElementById('activeStrip');
  strip.innerHTML = '';
  let any = false;
  state.alarms.forEach((a,i) => {
    if (!a.on) return; any = true;
    strip.innerHTML += `
      <div class="crow">
        <div><div class="crow-label">${fmt(a.hour,a.min)}</div>
             <div class="crow-sub">Alarm ${i+1} · ${RT[a.rt]}</div></div>
        <span class="sbadge bon">On</span>
      </div>`;
  });
  if (!any) strip.innerHTML = '<div class="crow"><div class="crow-sub" style="padding:4px 0">No alarms active</div></div>';

  // Alarm editor
  loadAlarmEditor();

  // Ringing overlay
  const ov = document.getElementById('ringOv');
  if (state.ringing) {
    ov.classList.remove('hidden');
    const ri = state.ringIdx;
    let icon='⏰', type='', time='', desc='', canSnooze=false, snoozeMin=0;
    if (ri === -1) {
      icon='🌙'; type='Bedtime'; time=fmt(state.schedule.sleepHour,state.schedule.sleepMin);
      desc='Time to wind down';
    } else if (ri === -2) {
      icon='☀️'; type='Wake Up'; time=fmt(state.schedule.wakeHour,state.schedule.wakeMin);
      desc='Good morning';
    } else {
      const a = state.alarms[ri];
      icon='⏰'; type=`Alarm ${ri+1}`; time=fmt(a.hour,a.min);
      desc=RT[a.rt]; canSnooze=(a.snooze>0); snoozeMin=a.snooze;
    }
    document.getElementById('ringIcon').textContent = icon;
    document.getElementById('ringType').textContent = type;
    document.getElementById('ringTime').textContent = time;
    document.getElementById('ringDesc').textContent = desc;
    const cb = document.getElementById('ringClap');
    cb.textContent = canSnooze ? '👏 ×3 dismiss  ·  👏 ×5 snooze' : '👏 ×3 dismiss';
    const sb = document.getElementById('snzBtn');
    if (canSnooze) { sb.classList.remove('hidden'); sb.textContent = `Snooze ${snoozeMin}m`; }
    else sb.classList.add('hidden');
  } else {
    ov.classList.add('hidden');
  }
}

function loadAlarmEditor(force) {
  const i = parseInt(document.getElementById('alarmSel').value);
  currentAlarm = i;
  if (!state.alarms) return;
  const a = state.alarms[i];
  document.getElementById('edTitle').textContent = `Alarm ${i+1}`;
  document.getElementById('edSub').textContent   = RT[a.rt];
  // Only overwrite editor fields if user is not touching them (or forced by selector change)
  if (force || !userActive) {
    document.getElementById('aEnabled').checked = a.on;
    document.getElementById('aTime').value      = fmt(a.hour, a.min);
    document.getElementById('aRingtone').value  = a.rt;
    document.getElementById('aSnooze').value    = a.snooze;
  }
}

// ── Helpers ──────────────────────────────────────────────
function fmt(h, m) {
  return String(h).padStart(2,'0') + ':' + String(m).padStart(2,'0');
}
function setBadge(id, on) {
  const el = document.getElementById(id);
  el.textContent = on ? 'Active' : 'Off';
  el.className   = 'sbadge ' + (on ? 'bon' : 'boff');
}
function showToast(msg) {
  const t = document.getElementById('toast');
  t.textContent = msg; t.classList.add('show');
  setTimeout(() => t.classList.remove('show'), 2500);
}

// ── API calls ────────────────────────────────────────────
function apiPost(url, body={}) {
  return fetch(url, {
    method: 'POST',
    headers: {'Content-Type':'application/json'},
    body: JSON.stringify(body)
  }).then(r => r.json()).then(r => {
    if (r.ok) fetchState();
    return r;
  });
}

function saveSchedule() {
  const t1 = document.getElementById('sleeptime').value;
  const t2 = document.getElementById('waketime').value;
  if (!t1 || !t2) { showToast('Please set both times'); return; }
  const btn = event.target;
  btn.disabled = true; btn.textContent = 'Saving...';
  apiPost('/api/schedule', {
    sleepH: parseInt(t1), sleepM: parseInt(t1.split(':')[1]),
    sleepOn: document.getElementById('sleepenabled').checked,
    sleepRt: parseInt(document.getElementById('sleepringtone').value),
    wakeH:  parseInt(t2), wakeM:  parseInt(t2.split(':')[1]),
    wakeOn: document.getElementById('wakeenabled').checked,
    wakeRt: parseInt(document.getElementById('wakeringtone').value)
  }).then(() => {
    showToast('Schedule saved');
    btn.disabled=false; btn.textContent='Save Schedule';
  });
}

function saveAlarm() {
  const t = document.getElementById('aTime').value;
  if (!t) { showToast('Please set a time'); return; }
  const btn = event.target;
  btn.disabled=true; btn.textContent='Saving...';
  apiPost('/api/alarm', {
    idx:      currentAlarm,
    hour:     parseInt(t),
    min:      parseInt(t.split(':')[1]),
    on:       document.getElementById('aEnabled').checked,
    snooze:   parseInt(document.getElementById('aSnooze').value),
    ringtone: parseInt(document.getElementById('aRingtone').value)
  }).then(() => {
    showToast('Alarm saved');
    btn.disabled=false; btn.textContent='Save Alarm';
  });
}

function disableAll() {
  if (!confirm('Disable all 10 alarms?')) return;
  apiPost('/api/disableall').then(() => showToast('All alarms disabled'));
}
</script>
</body>
</html>
)=====";

// ════════════════════════════════════════════════════════
//  JSON API HELPERS
// ════════════════════════════════════════════════════════
WebServer server(80);

// Build state JSON — small and fast
String buildStateJSON() {
  String j;
  j.reserve(512);
  j = "{";
  // Time
  j += "\"hour\":" + String(curHour) + ",";
  j += "\"min\":"  + String(curMin)  + ",";
  j += "\"sec\":"  + String(curSec)  + ",";
  j += "\"synced\":" + String(timeSynced ? "true" : "false") + ",";
  // Ringing
  j += "\"ringing\":" + String(isRinging ? "true" : "false") + ",";
  j += "\"ringIdx\":" + String(ringIdx) + ",";
  // Schedule
  j += "\"schedule\":{";
  j += "\"sleepHour\":"  + String(schedule.sleepHour)    + ",";
  j += "\"sleepMin\":"   + String(schedule.sleepMinute)  + ",";
  j += "\"sleepOn\":"    + String(schedule.sleepEnabled ? "true":"false") + ",";
  j += "\"sleepRt\":"    + String(schedule.sleepRingtone)+ ",";
  j += "\"wakeHour\":"   + String(schedule.wakeHour)     + ",";
  j += "\"wakeMin\":"    + String(schedule.wakeMinute)   + ",";
  j += "\"wakeOn\":"     + String(schedule.wakeEnabled ? "true":"false") + ",";
  j += "\"wakeRt\":"     + String(schedule.wakeRingtone);
  j += "},";
  // Alarms
  j += "\"alarms\":[";
  for (int i=0; i<MAX_ALARMS; i++) {
    j += "{";
    j += "\"hour\":"   + String(alarms[i].hour)     + ",";
    j += "\"min\":"    + String(alarms[i].minute)   + ",";
    j += "\"on\":"     + String(alarms[i].enabled ? "true":"false") + ",";
    j += "\"snooze\":" + String(alarms[i].snooze)   + ",";
    j += "\"rt\":"     + String(alarms[i].ringtone);
    j += "}";
    if (i < MAX_ALARMS-1) j += ",";
  }
  j += "]}";
  return j;
}

// ── Minimal JSON parser helpers ───────────────────────────
int jsonInt(const String& json, const char* key) {
  String k = "\"" + String(key) + "\":";
  int idx = json.indexOf(k);
  if (idx < 0) return 0;
  idx += k.length();
  return json.substring(idx).toInt();
}
bool jsonBool(const String& json, const char* key) {
  String k = "\"" + String(key) + "\":";
  int idx = json.indexOf(k);
  if (idx < 0) return false;
  idx += k.length();
  return json.substring(idx, idx+4) == "true";
}

// ── Route handlers ────────────────────────────────────────

void handleRoot() {
  // ETag prevents re-download if browser already has the page
  const char* etag = "\"v1\"";
  if (server.header("If-None-Match") == etag) {
    server.send(304);
    return;
  }
  server.sendHeader("Cache-Control", "max-age=604800"); // 7 days
  server.sendHeader("ETag", etag);
  server.sendHeader("Connection", "close");
  size_t len = strlen_P(HTML_PAGE);
  server.setContentLength(len);
  server.send(200, "text/html", "");
  const char* p = HTML_PAGE;
  size_t remaining = len;
  while (remaining > 0) {
    size_t chunk = remaining > 1024 ? 1024 : remaining;
    char buf[1025];
    memcpy_P(buf, p, chunk);
    buf[chunk] = 0;
    server.sendContent(buf, chunk);
    p += chunk;
    remaining -= chunk;
    yield();
  }
  server.sendContent("");
}

void handleState() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-cache, no-store");
  server.sendHeader("Connection", "close");
  char j[800];
  int pos = 0;
  pos += snprintf(j+pos, sizeof(j)-pos,
    "{\"hour\":%d,\"min\":%d,\"sec\":%d,"
    "\"synced\":%s,\"ringing\":%s,\"ringIdx\":%d,"
    "\"schedule\":{"
      "\"sleepHour\":%d,\"sleepMin\":%d,\"sleepOn\":%s,\"sleepRt\":%d,"
      "\"wakeHour\":%d,\"wakeMin\":%d,\"wakeOn\":%s,\"wakeRt\":%d"
    "},\"alarms\":[",
    curHour, curMin, curSec,
    timeSynced?"true":"false",
    isRinging?"true":"false",
    ringIdx,
    schedule.sleepHour, schedule.sleepMinute,
    schedule.sleepEnabled?"true":"false", schedule.sleepRingtone,
    schedule.wakeHour, schedule.wakeMinute,
    schedule.wakeEnabled?"true":"false", schedule.wakeRingtone
  );
  for (int i=0; i<MAX_ALARMS; i++) {
    pos += snprintf(j+pos, sizeof(j)-pos,
      "%s{\"hour\":%d,\"min\":%d,\"on\":%s,\"snooze\":%d,\"rt\":%d}",
      i>0?",":"",
      alarms[i].hour, alarms[i].minute,
      alarms[i].enabled?"true":"false",
      alarms[i].snooze, alarms[i].ringtone
    );
  }
  snprintf(j+pos, sizeof(j)-pos, "]}");
  server.send(200, "application/json", j);
}

void handleSaveAlarm() {
  if (!server.hasArg("plain")) { server.send(400); return; }
  String body = server.arg("plain");
  // Parse JSON manually — no library needed for this simple structure
  int idx      = jsonInt(body, "idx");
  int hour     = jsonInt(body, "hour");
  int min      = jsonInt(body, "min");
  bool on      = jsonBool(body, "on");
  int snooze   = jsonInt(body, "snooze");
  int ringtone = jsonInt(body, "ringtone");
  idx = constrain(idx, 0, MAX_ALARMS-1);
  alarms[idx].hour     = constrain(hour, 0, 23);
  alarms[idx].minute   = constrain(min,  0, 59);
  alarms[idx].enabled  = on;
  alarms[idx].snooze   = constrain(snooze, 0, 15);
  alarms[idx].ringtone = constrain(ringtone, 0, NUM_RINGTONES-1);
  server.send(200, "application/json", "{\"ok\":true}");
  server.client().flush();
  pendingSaveAlarms = true;
  saveAfterMs = millis() + 200;
}

void handleSaveSchedule() {
  if (!server.hasArg("plain")) { server.send(400); return; }
  String body = server.arg("plain");
  schedule.sleepHour     = constrain(jsonInt(body,"sleepH"),  0, 23);
  schedule.sleepMinute   = constrain(jsonInt(body,"sleepM"),  0, 59);
  schedule.sleepEnabled  = jsonBool(body,"sleepOn");
  schedule.sleepRingtone = constrain(jsonInt(body,"sleepRt"), 0, NUM_RINGTONES-1);
  schedule.wakeHour      = constrain(jsonInt(body,"wakeH"),   0, 23);
  schedule.wakeMinute    = constrain(jsonInt(body,"wakeM"),   0, 59);
  schedule.wakeEnabled   = jsonBool(body,"wakeOn");
  schedule.wakeRingtone  = constrain(jsonInt(body,"wakeRt"),  0, NUM_RINGTONES-1);
  server.send(200, "application/json", "{\"ok\":true}");
  server.client().flush();
  pendingSaveSchedule = true;
  saveAfterMs = millis() + 200;
}

void handleDisableAll() {
  for (int i=0; i<MAX_ALARMS; i++) alarms[i].enabled = 0;
  server.send(200, "application/json", "{\"ok\":true}");
  server.client().flush();
  pendingSaveAlarms = true;
  saveAfterMs = millis() + 200;
}

void handleDismiss() {
  doDismiss();
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleSnooze() {
  doSnooze();
  server.send(200, "application/json", "{\"ok\":true}");
}

// ── Setup ─────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("==============================");
  Serial.println("  ESP32-C3 Alarm Clock Boot   ");
  Serial.println("==============================");

  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  loadAlarms();
  loadSchedule();
  setupWiFi();
  timeSynced = syncNTP();

  server.on("/",              HTTP_GET,  handleRoot);
  server.on("/api/state",     HTTP_GET,  handleState);
  server.on("/api/alarm",     HTTP_POST, handleSaveAlarm);
  server.on("/api/schedule",  HTTP_POST, handleSaveSchedule);
  server.on("/api/disableall",HTTP_POST, handleDisableAll);
  server.on("/api/dismiss",   HTTP_POST, handleDismiss);
  server.on("/api/snooze",    HTTP_POST, handleSnooze);
  server.onNotFound([]() {
    server.sendHeader("Location","http://192.168.4.1");
    server.send(302);
  });

  const char* headers[] = {"If-None-Match"};
  server.collectHeaders(headers, 1);
  server.begin();
  Serial.println("[HTTP] Ready — http://192.168.4.1");
}

// ── Loop ──────────────────────────────────────────────────
void loop() {
  // 1. Web clients — tight burst, highest priority
  unsigned long start = millis();
  while (millis() - start < 30) {
    server.handleClient();
    yield();
  }

  // 2. Time + alarm check every 500ms
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck >= 500) {
    lastCheck = millis();
    updateTime();
    checkAlarms();
  }

  // 3. Mic — fast analog read, no blocking
  pollMic();

  // 4. Buzzer — non-blocking
  if (isRinging) runBuzzer();
  else           stopBuzzer();

  // 5. Deferred NVS saves — only when no client active + 200ms after last request
  if ((pendingSaveAlarms || pendingSaveSchedule) && millis() > saveAfterMs) {
    // Drain any pending clients first
    for (int i=0; i<5; i++) { server.handleClient(); yield(); }
    if (pendingSaveAlarms)   { saveAlarms();   pendingSaveAlarms   = false; }
    if (pendingSaveSchedule) { saveSchedule(); pendingSaveSchedule = false; }
  }

  // 6. NTP re-sync every 30 min — only when not ringing
  static unsigned long lastSync = 0;
  if (!isRinging && millis() - lastSync > 30UL*60*1000) {
    lastSync = millis();
    timeSynced = syncNTP();
  }
}
