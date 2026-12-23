/*
 * Cardputer ADV Groovebox
 * 8 声部合成器 + 鼓机 + 16 步序列器 + 琶音器
 *
 * 音频：M5Unified Speaker 虚拟声道 0，32kHz 单声道，10ms 分块三缓冲流式喂入
 * 键盘：TCA8418 (ADV) 中断驱动，支持多键同时按
 */

#include "M5Cardputer.h"
#include <math.h>
#include <stdio.h>

// ---------------- 音频参数 ------------------------
#define SR            32000
#define CHUNK         320          // 10ms
#define SPK_CH        0
#define NVOICE        8
#define TWO_PI_F      6.28318530718f

// 离屏画布：所有绘制先进内存，再一次性推屏，避免边刷黑边重画造成闪烁
M5Canvas canvas(&M5Cardputer.Display);

// ---------------- 音色 ------------------------
enum { W_SINE, W_SAW, W_SQUARE, W_TRI, W_NOISE, W_COUNT };
static const char* WAVE_NAME[W_COUNT] = {"SIN", "SAW", "SQR", "TRI", "NOI"};

// ---------------- 声部 ------------------------
struct Voice {
  bool     active   = false;
  bool     drum     = false;
  uint8_t  kind     = 0;         // 鼓类型 1..5
  uint8_t  wave     = W_SAW;
  float    phase    = 0.0f;
  float    inc      = 0.0f;
  float    env      = 0.0f;
  float    aRate    = 0.0f;
  float    dRate    = 0.0f;
  float    sLevel   = 0.7f;
  float    rRate    = 0.0f;
  uint8_t  stage    = 0;         // 0 atk 1 dec 2 sus 3 rel
  uint8_t  keyId    = 0xFF;
  uint32_t age      = 0;
  float    amp      = 0.14f;
  float    hpf      = 0.0f;      // hat 高通状态
};

static Voice voices[NVOICE];

// ---------------- 全局状态 ------------------------
static uint8_t  curWave   = W_SAW;
static uint8_t  octave    = 4;        // 3..6
static uint32_t bpm       = 120;      // 60..200
static uint8_t  volume    = 80;

static bool     seqPlaying = false;
static bool     seqRec     = false;
static bool     arpOn      = false;
static uint8_t  seqStep    = 0;

static uint8_t  notePat[16];          // 0 = 空，否则 MIDI 音符
static uint8_t  drumPat[16];          // 0 = 空，1..5 鼓

static uint32_t lastStepUs = 0;
static uint32_t lastArpUs  = 0;
static uint8_t  arpIndex   = 0;

static volatile float peakAbs = 0.0f; // 电平表用

// UI 脏标记
static bool dirtyAll  = true;
static bool dirtyGrid = true;

// ---------------- 振荡器 ------------------------
static inline float oscSample(uint8_t w, float ph)
{
  switch (w) {
    case W_SINE:   return sinf(ph * TWO_PI_F);
    case W_SAW:    return 2.0f * ph - 1.0f;
    case W_SQUARE: return (ph < 0.5f) ? 1.0f : -1.0f;
    case W_TRI:    return 1.0f - 4.0f * fabsf(ph - 0.5f);
    default:       return ((float)(esp_random() & 0xFFFF) / 32768.0f) - 1.0f;
  }
}

static inline float noiseSample(void)
{
  return ((float)(esp_random() & 0xFFFF) / 32768.0f) - 1.0f;
}

// ---------------- 声部分配 ------------------------
static Voice* allocVoice(void)
{
  for (int i = 0; i < NVOICE; i++)
    if (!voices[i].active) return &voices[i];
  // 没有空闲就抢包络最低的
  Voice* worst = &voices[0];
  for (int i = 1; i < NVOICE; i++)
    if (voices[i].env < worst->env) worst = &voices[i];
  return worst;
}

static void triggerNote(uint32_t midi, uint8_t keyId, bool oneShot, float amp)
{
  Voice* v = allocVoice();
  float f  = 440.0f * powf(2.0f, ((float)midi - 69.0f) / 12.0f);
  v->active = true;
  v->drum   = false;
  v->wave   = curWave;
  v->phase  = 0.0f;
  v->inc    = f / (float)SR;
  v->env    = 0.0f;
  v->stage  = 0;
  v->keyId  = keyId;
  v->amp    = amp;
  v->aRate  = 1.0f / (0.006f * SR);
  if (oneShot) {
    v->sLevel = 0.0f;
    v->dRate  = 1.0f / (0.18f * SR);   // 180ms 衰减到 0
    v->rRate  = 1.0f / (0.05f * SR);
  } else {
    v->sLevel = 0.75f;
    v->dRate  = (1.0f - v->sLevel) / (0.045f * SR);
    v->rRate  = v->sLevel / (0.055f * SR);
  }
}

static void releaseVoice(uint8_t keyId)
{
  for (int i = 0; i < NVOICE; i++) {
    Voice* v = &voices[i];
    if (v->active && !v->drum && v->keyId == keyId && v->stage != 3) {
      v->stage = 3;
    }
  }
}

static void triggerDrum(uint8_t kind)
{
  Voice* v = allocVoice();
  v->active = true;
  v->drum   = true;
  v->kind   = kind;
  v->age    = 0;
  v->phase  = 0.0f;
  v->env    = 1.0f;
  v->hpf    = 0.0f;
  v->keyId  = 0xFE;
  v->amp    = 0.30f;
}

// ---------------- 音频渲染 ------------------------
static void renderChunk(int16_t* out, int n)
{
  float localPeak = 0.0f;
  for (int i = 0; i < n; i++) {
    float mix = 0.0f;
    for (int k = 0; k < NVOICE; k++) {
      Voice& v = voices[k];
      if (!v.active) continue;
      float s = 0.0f;

      if (v.drum) {
        float t = (float)v.age / (float)SR;
        v.age++;
        switch (v.kind) {
          case 1: { // 底鼓
            float fq = 55.0f + 320.0f * expf(-t / 0.030f);
            v.phase += fq / (float)SR;
            if (v.phase >= 1.0f) v.phase -= 1.0f;
            s = sinf(v.phase * TWO_PI_F) * expf(-t / 0.10f);
            if (t < 0.004f) s += (1.0f - t / 0.004f) * 0.6f;
            if (t > 0.35f) v.active = false;
          } break;
          case 2: { // 军鼓
            float e = expf(-t / 0.10f);
            v.phase += 180.0f / (float)SR;
            if (v.phase >= 1.0f) v.phase -= 1.0f;
            s = noiseSample() * e * 0.8f
              + sinf(v.phase * TWO_PI_F) * expf(-t / 0.05f) * 0.35f;
            if (t > 0.30f) v.active = false;
          } break;
          case 3: { // 踩镲
            float nz = noiseSample();
            float hp = nz - v.hpf;
            v.hpf    = nz;
            s = hp * expf(-t / 0.020f) * 0.55f;
            if (t > 0.08f) v.active = false;
          } break;
          case 4: { // 拍手
            float gate = 1.0f;
            if (t > 0.012f && t < 0.018f) gate = 0.2f;
            if (t > 0.024f && t < 0.030f) gate = 0.2f;
            s = noiseSample() * expf(-t / 0.070f) * gate * 0.75f;
            if (t > 0.25f) v.active = false;
          } break;
          case 5: { // 嗵鼓
            float fq = 140.0f + 120.0f * expf(-t / 0.050f);
            v.phase += fq / (float)SR;
            if (v.phase >= 1.0f) v.phase -= 1.0f;
            s = sinf(v.phase * TWO_PI_F) * expf(-t / 0.120f);
            if (t > 0.40f) v.active = false;
          } break;
        }
      } else {
        switch (v.stage) {
          case 0:
            v.env += v.aRate;
            if (v.env >= 1.0f) { v.env = 1.0f; v.stage = 1; }
            break;
          case 1:
            v.env -= v.dRate;
            if (v.env <= v.sLevel) { v.env = v.sLevel; v.stage = (v.sLevel <= 0.0f) ? 3 : 2; }
            break;
          case 2:
            break;
          case 3:
            v.env -= v.rRate;
            if (v.env <= 0.0f) { v.env = 0.0f; v.active = false; }
            break;
        }
        if (!v.active) continue;
        s = oscSample(v.wave, v.phase) * v.env;
        v.phase += v.inc;
        if (v.phase >= 1.0f) v.phase -= 1.0f;
      }

      mix += s * v.amp;
    }
    if (fabsf(mix) > localPeak) localPeak = fabsf(mix);

    int32_t v16 = (int32_t)(mix * 32767.0f);
    if (v16 > 32767) v16 = 32767;
    if (v16 < -32768) v16 = -32768;
    out[i] = (int16_t)v16;
  }
  peakAbs = localPeak;
}

static void audioTask(void*)
{
  static int16_t bufs[3][CHUNK];
  static int     bi = 0;
  for (;;) {
    if (M5.Speaker.isPlaying(SPK_CH) < 2) {
      renderChunk(bufs[bi], CHUNK);
      M5.Speaker.playRaw(bufs[bi], CHUNK, SR, false, 1, SPK_CH, false);
      bi = (bi + 1) % 3;
    }
    vTaskDelay(1);
  }
}

// ---------------- 键盘映射 ------------------------
static int8_t keySemi(uint8_t x, uint8_t y)
{
  if (y == 3) {
    if (x >= 3 && x <= 9) { static const int8_t m[7] = {0, 2, 4, 5, 7, 9, 11}; return m[x - 3]; }
  } else if (y == 2) {
    if (x == 3) return 1;
    if (x == 4) return 3;
    if (x == 6) return 6;
    if (x == 7) return 8;
    if (x == 8) return 10;
  } else if (y == 1) {
    if (x >= 1 && x <= 7) { static const int8_t m[7] = {12, 14, 16, 17, 19, 21, 23}; return m[x - 1]; }
  } else if (y == 0) {
    if (x == 2) return 13;
    if (x == 3) return 15;
    if (x == 5) return 18;
    if (x == 6) return 20;
    if (x == 7) return 22;
  }
  return -1;
}

static int8_t keyDrum(uint8_t x, uint8_t y)
{
  if (y == 0) {
    if (x == 1)  return 1;   // 1 底鼓
    if (x == 4)  return 2;   // 4 军鼓
    if (x == 8)  return 3;   // 8 踩镲
    if (x == 9)  return 4;   // 9 拍手
    if (x == 10) return 5;   // 0 嗵鼓
  }
  return -1;
}

enum { C_NONE, C_WAVE, C_ARP, C_REC, C_OCTD, C_OCTU,
       C_BPMD, C_BPMU, C_PLAY, C_CLEAR, C_SUST };

static uint8_t keyCtrl(uint8_t x, uint8_t y)
{
  if (y == 1) {
    if (x == 8)  return C_WAVE;
    if (x == 9)  return C_ARP;
    if (x == 10) return C_REC;
    if (x == 11) return C_OCTD;
    if (x == 12) return C_OCTU;
  } else if (y == 2) {
    if (x == 9)  return C_BPMD;
    if (x == 10) return C_BPMU;
    if (x == 13) return C_PLAY;
  } else if (y == 0) {
    if (x == 13) return C_CLEAR;
  } else if (y == 3) {
    if (x == 13) return C_SUST;
  }
  return C_NONE;
}

// ---------------- 音符名 ------------------------
static void noteName(uint32_t midi, char* buf, size_t n)
{
  static const char* N[12] = {"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"};
  if (midi == 0) { snprintf(buf, n, "--"); return; }
  snprintf(buf, n, "%s%d", N[midi % 12], (int)(midi / 12) - 1);
}

static const char* drumName(uint8_t k)
{
  switch (k) {
    case 1: return "KICK";
    case 2: return "SNAR";
    case 3: return "HAT";
    case 4: return "CLAP";
    case 5: return "TOM";
  }
  return "-";
}

// ---------------- 界面 ------------------------
static uint32_t lastNoteMidi = 0;
static uint32_t lastDrumKind = 0;

static void drawStatus(void)
{
  auto& d = canvas;
  d.fillRect(0, 0, 240, 20, TFT_BLACK);
  d.setTextFont(&fonts::Font0);
  d.setTextSize(1);
  d.setTextColor(TFT_WHITE, TFT_BLACK);

  char b1[64];
  snprintf(b1, sizeof(b1), "BPM%3lu OCT%d %s V%3d",
           (unsigned long)bpm, (int)octave, WAVE_NAME[curWave], (int)volume);
  d.drawString(b1, 2, 1);

  char b2[64];
  snprintf(b2, sizeof(b2), "SEQ:%s REC:%s ARP:%s",
           seqPlaying ? "ON " : "OFF",
           seqRec ? "ON " : "OFF",
           arpOn ? "ON " : "OFF");
  d.setTextColor(seqPlaying ? TFT_GREEN : TFT_SILVER, TFT_BLACK);
  d.drawString(b2, 2, 11);
}

static void drawGrid(void)
{
  auto& d = canvas;
  d.fillRect(0, 22, 240, 32, TFT_BLACK);
  d.setTextFont(&fonts::Font0);
  d.setTextSize(1);

  for (int i = 0; i < 16; i++) {
    int x = 8 + i * 14;
    bool isCur = (i == seqStep);

    uint16_t fill = TFT_BLACK;
    if (notePat[i]) fill = TFT_NAVY;
    if (drumPat[i]) fill = TFT_MAROON;

    d.fillRect(x, 22, 13, 30, fill);
    d.drawRect(x, 22, 13, 30, isCur ? TFT_YELLOW : TFT_DARKGREY);
    if (isCur) d.drawRect(x + 1, 23, 11, 28, TFT_YELLOW);

    d.setTextColor(TFT_SILVER, fill);
    char idx[4];
    snprintf(idx, sizeof(idx), "%X", i);
    d.drawString(idx, x + 3, 23);

    d.setTextColor(TFT_WHITE, fill);
    if (notePat[i]) {
      char nm[8];
      noteName(notePat[i], nm, sizeof(nm));
      // 只画音名首字母，避免溢出
      d.drawString(String(nm).substring(0, 2), x + 1, 34);
    } else if (drumPat[i]) {
      d.setTextColor(TFT_ORANGE, fill);
      d.drawString(String(drumName(drumPat[i])).substring(0, 1), x + 4, 34);
    }
  }
}

static void drawBig(void)
{
  auto& d = canvas;
  d.fillRect(0, 56, 240, 34, TFT_BLACK);

  d.setTextFont(&fonts::FreeSans12pt7b);
  d.setTextSize(1);
  d.setTextColor(TFT_YELLOW, TFT_BLACK);
  char nm[8];
  noteName(lastNoteMidi, nm, sizeof(nm));
  d.drawString(nm, 4, 58);

  d.setTextFont(&fonts::Font0);
  d.setTextColor(TFT_CYAN, TFT_BLACK);
  char w[24];
  snprintf(w, sizeof(w), "%s %s", WAVE_NAME[curWave],
           (lastDrumKind ? drumName(lastDrumKind) : ""));
  d.drawString(w, 90, 62);

  // 电平条
  d.drawRect(90, 74, 144, 10, TFT_DARKGREY);
}

static void drawMeter(void)
{
  auto& d = canvas;
  int w = (int)(peakAbs * 142.0f);
  if (w < 0) w = 0;
  if (w > 142) w = 142;
  d.fillRect(91, 75, 142, 8, TFT_BLACK);
  if (w > 0) d.fillRect(91, 75, w, 8, (w > 120) ? TFT_RED : TFT_GREEN);
}

// 24 个半音 -> 白键序号（-1 表示黑键）
static const int8_t WHITE_IDX[12] = {0, -1, 1, -1, 2, 3, -1, 4, -1, 5, -1, 6};

static void drawKeyboard(uint64_t pressed, uint32_t heldSemis)
{
  auto& d = canvas;
  d.fillRect(0, 92, 240, 43, TFT_BLACK);
  d.setTextFont(&fonts::Font0);
  d.setTextSize(1);

  const int KW = 17, KH = 40, KY = 94;
  for (int i = 0; i < 14; i++) {
    int x = 1 + i * KW;
    bool on = false;
    for (int s = 0; s < 24; s++) {
      if (!(heldSemis & (1u << s))) continue;
      if (WHITE_IDX[s % 12] < 0) continue;
      if ((s / 12) * 7 + WHITE_IDX[s % 12] == i) { on = true; break; }
    }
    d.fillRect(x, KY, KW - 1, KH, on ? TFT_WHITE : TFT_LIGHTGREY);
    d.drawRect(x, KY, KW - 1, KH, TFT_BLACK);
  }

  // 黑键
  for (int s = 0; s < 24; s++) {
    if (WHITE_IDX[s % 12] >= 0) continue;
    int oct = s / 12;
    int wb  = WHITE_IDX[(s % 12) + 1];  // 右侧白键序号（如 C# 右侧是 D）
    if (wb < 0) continue;
    int boundary = oct * 7 + wb;
    int x = 1 + boundary * KW - 5;
    bool on = (heldSemis & (1u << s));
    d.fillRect(x, KY, 10, 24, on ? TFT_YELLOW : TFT_BLACK);
    d.drawRect(x, KY, 10, 24, TFT_DARKGREY);
  }
}

static void drawAll(uint64_t pressed, uint32_t heldSemis)
{
  drawStatus();
  drawGrid();
  drawBig();
  drawMeter();
  drawKeyboard(pressed, heldSemis);
}

// ---------------- 动作 ------------------------
static void doControl(uint8_t c)
{
  switch (c) {
    case C_WAVE:
      curWave = (curWave + 1) % W_COUNT;
      dirtyAll = true;
      break;
    case C_ARP:
      arpOn = !arpOn;
      dirtyAll = true;
      break;
    case C_REC:
      seqRec = !seqRec;
      if (seqRec) seqPlaying = false;
      dirtyAll = true;
      break;
    case C_OCTD:
      if (octave > 2) octave--;
      dirtyAll = true;
      break;
    case C_OCTU:
      if (octave < 6) octave++;
      dirtyAll = true;
      break;
    case C_BPMD:
      if (bpm >= 70) bpm -= 10;
      dirtyAll = true;
      break;
    case C_BPMU:
      if (bpm <= 190) bpm += 10;
      dirtyAll = true;
      break;
    case C_PLAY:
      seqPlaying = !seqPlaying;
      if (seqPlaying) {
        seqStep   = 0;
        lastStepUs = micros();
        seqRec    = false;
      }
      dirtyAll = true;
      break;
    case C_CLEAR:
      memset(notePat, 0, sizeof(notePat));
      memset(drumPat, 0, sizeof(drumPat));
      seqStep  = 0;
      dirtyGrid = true;
      dirtyAll  = true;
      break;
    default:
      break;
  }
}

// ---------------- 主循环 ------------------------
static uint64_t prevBits    = 0;
static bool     sustainHeld = false;
static uint8_t  lastKeyId   = 0;

static uint32_t heldSemisNow = 0;

void setup()
{
  auto cfg = M5.config();
  M5Cardputer.begin(cfg, true);

  Serial.begin(115200);
  M5Cardputer.Display.setRotation(1);
  M5Cardputer.Display.fillScreen(TFT_BLACK);

  canvas.setColorDepth(16);
  canvas.createSprite(240, 135);
  canvas.setTextWrap(false);
  canvas.fillScreen(TFT_BLACK);

  M5.Speaker.begin();
  M5.Speaker.setVolume(volume);

  memset(notePat, 0, sizeof(notePat));
  memset(drumPat, 0, sizeof(drumPat));

  xTaskCreatePinnedToCore(audioTask, "audio", 8192, nullptr, 6, nullptr, 0);

  Serial.println("Cardputer Groovebox ready");
  drawAll(0, 0);
}

void loop()
{
  M5Cardputer.update();

  // ---------- 键盘 ----------
  uint64_t bits = 0;
  heldSemisNow  = 0;
  for (const auto& p : M5Cardputer.Keyboard.keyList()) {
    uint8_t x = p.x, y = p.y;
    bits |= (1ULL << (y * 14 + x));
    int8_t semi = keySemi(x, y);
    if (semi >= 0) heldSemisNow |= (1u << semi);
  }

  uint64_t added   = bits & ~prevBits;
  uint64_t removed = prevBits & ~bits;

  sustainHeld = (bits & (1ULL << (3 * 14 + 13))) != 0;

  for (int y = 0; y < 4; y++) {
    for (int x = 0; x < 14; x++) {
      uint64_t m = 1ULL << (y * 14 + x);

      if (added & m) {
        uint8_t ctrl = keyCtrl(x, y);
        if (ctrl != C_NONE) {
          doControl(ctrl);
          continue;
        }

        int8_t semi = keySemi(x, y);
        int8_t drm  = keyDrum(x, y);

        if (semi >= 0) {
          uint32_t midi = (uint32_t)(12 * (octave + 1) + semi);
          lastNoteMidi  = midi;
          lastDrumKind  = 0;

          if (seqRec && !seqPlaying) {
            notePat[seqStep] = (uint8_t)midi;
            seqStep = (seqStep + 1) & 15;
            dirtyGrid = true;
          } else if (!arpOn) {
            uint8_t kid = (uint8_t)(y * 14 + x);
            lastKeyId = kid;
            triggerNote(midi, kid, false, 0.14f);
          }
          dirtyAll = true;
        } else if (drm > 0) {
          lastDrumKind = drm;
          lastNoteMidi = 0;
          if (seqRec && !seqPlaying) {
            drumPat[seqStep] = drm;
            dirtyGrid = true;
          } else {
            triggerDrum(drm);
          }
          dirtyAll = true;
        }
      }

      if (removed & m) {
        int8_t semi = keySemi(x, y);
        if (semi >= 0 && !sustainHeld && !arpOn) {
          releaseVoice((uint8_t)(y * 14 + x));
        }
        dirtyAll = true;
      }
    }
  }
  prevBits = bits;

  // ---------- 节拍 ----------
  uint32_t stepUs = (60000000UL / bpm) / 4;   // 16 分音符
  uint32_t now    = micros();

  if (seqPlaying) {
    if (now - lastStepUs >= stepUs) {
      lastStepUs += stepUs;
      if (notePat[seqStep]) triggerNote(notePat[seqStep], 0xFE, true, 0.13f);
      if (drumPat[seqStep]) triggerDrum(drumPat[seqStep]);
      if (notePat[seqStep]) { lastNoteMidi = notePat[seqStep]; lastDrumKind = 0; }
      seqStep = (seqStep + 1) & 15;
      dirtyGrid = true;
    }
  } else if (arpOn && heldSemisNow) {
    if (now - lastArpUs >= stepUs) {
      lastArpUs = now;
      for (int i = 0; i < 24; i++) {
        uint8_t s = (arpIndex + i) % 24;
        if (heldSemisNow & (1u << s)) {
          uint32_t midi = (uint32_t)(12 * (octave + 1) + s);
          lastNoteMidi = midi;
          triggerNote(midi, 0xFD, true, 0.13f);
          arpIndex = (s + 1) % 24;
          break;
        }
      }
    }
  }

  // ---------- 界面 ----------
  static uint32_t lastMeter = 0;
  if (now - lastMeter > 100000) {   // 电平表 10fps 刷新
    lastMeter = now;
    dirtyAll  = true;
  }

  static uint32_t lastPush = 0;
  if (dirtyAll && (millis() - lastPush) >= 25) {   // 限速 40fps，整屏一次推，不闪
    drawAll(bits, heldSemisNow);
    canvas.pushSprite(0, 0);
    lastPush  = millis();
    dirtyAll  = false;
    dirtyGrid = false;
  }

  delay(2);
}
