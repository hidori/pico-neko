/*
 * neko for Raspberry Pi Pico
 *
 * X Window 版 xneko (Masayuki Koba, 1990, Public Domain) の猫を
 * Raspberry Pi Pico などの RP2040 ボード + SSD1306 (128x64) + MPU6050 で動かす素朴な電子ペット。
 *
 * - 猫は 256x256 の世界にいて、OLED は猫を常に画面中央にとらえて世界を覗く。世界の外は塗りつぶす。
 * - 傾けると、ゼロ位置からの相対的な傾きの方向 (8 方向) に猫が走る。
 * - ボタンのクリックでゼロ位置を再設定し、猫を世界の中央に戻してお座りさせる。
 * - ボタンの長押しで白黒反転。ゼロ位置と反転状態は EEPROM (フラッシュ) に保存する。
 *
 * ボード: arduino-pico (Earle Philhower 版) で使うボードを選ぶ
 *        (作者の環境は「Waveshare RP2040 Zero」。Pico では GP29 が使えないので PIN_BUTTON を変える)
 * ライブラリ: Adafruit SSD1306, Adafruit GFX Library
 */

#include <Wire.h>
#include <EEPROM.h>
#include <math.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#include "src/neko_bitmaps.h"

// ---------------------------------------------------------------
// ハードウェア設定
// ---------------------------------------------------------------
const uint8_t PIN_I2C_SDA = 4;
const uint8_t PIN_I2C_SCL = 5;
const uint8_t PIN_BUTTON  = 29;     // 内蔵プルアップを使用。押すと LOW

const uint8_t OLED_ADDR    = 0x3C;
const uint8_t MPU6050_ADDR = 0x68;

const int SCREEN_W = 128;
const int SCREEN_H = 64;

// ---------------------------------------------------------------
// 調整用の値
// ---------------------------------------------------------------
// 処理と描画の周期。傾きの読み取り、位置の更新、画面の書き換えをこの周期で行う
const uint32_t FRAME_MS = 40;

// 絵の切り替え間隔 (xneko は 125ms)
const uint32_t ANIM_FRAME_MS = 250;

// 走る速さ (ピクセル/秒)。xneko の 16px/125ms と同じ
const float NEKO_SPEED_PX_PER_SEC = 128.0f;

// 各状態の長さ (ms)。xneko の 2 倍
const uint32_t NEKO_STOP_MS  = 2000;   // お座り
const uint32_t NEKO_JARE_MS  = 5000;   // 顔を洗う
const uint32_t NEKO_KAKI_MS  = 2000;   // 頭をかく
const uint32_t NEKO_AKUBI_MS = 1500;   // あくび
const uint32_t NEKO_AWAKE_MS = 1500;   // 目覚め
const uint32_t NEKO_TOGI_MS  = 5000;   // 壁をカリカリ

// 寝ているときは、絵を何コマごとに切り替えるか (xneko と同じ 4 コマ)
const uint32_t SLEEP_ANIM_FRAMES = 4;

// 傾きの不感帯 (度)。ON を超えたら傾いた、OFF を下回ったら水平とみなす
const float TILT_ON_DEG  = 8.0f;
const float TILT_OFF_DEG = 6.0f;

// 加速度の平滑化係数 (0 < a <= 1。小さいほど滑らか)
const float ACCEL_SMOOTHING = 0.12f;  // FRAME_MS ごとに適用

// センサーの軸と画面の向きの対応。
// 初期値は「MPU6050 の +X が画面の右、+Y が画面の上」を想定 (推定)。
// 実機で向きが合わない場合はここを変える。
const bool TILT_SWAP_XY  = false;   // センサーの X と Y を入れ替える
const bool TILT_INVERT_X = false;   // 画面の左右を反転する
const bool TILT_INVERT_Y = false;   // 画面の上下を反転する

// ボタン
const uint32_t BUTTON_DEBOUNCE_MS  = 20;
const uint32_t BUTTON_LONGPRESS_MS = 1000;

// 保存データが無いときの白黒反転 (true = 反転。黒い猫を白地に表示)
const bool DEFAULT_INVERTED = true;

// 世界
const int WORLD_W  = 256;
const int WORLD_H  = 256;
const int BITMAP_W = NEKO_BITMAP_W;  // 猫の絵の大きさ (src/neko_bitmaps.h)
const int BITMAP_H = NEKO_BITMAP_H;

// ---------------------------------------------------------------
// 猫の状態 (xneko と同じ並び)
// ---------------------------------------------------------------
enum NekoState {
  NEKO_STOP,      // 立ち止まった (お座り)
  NEKO_JARE,      // 顔を洗っている
  NEKO_KAKI,      // 頭を掻いている
  NEKO_AKUBI,     // あくびをしている
  NEKO_SLEEP,     // 寝てしまった
  NEKO_AWAKE,     // 目が覚めた
  NEKO_U_MOVE,
  NEKO_D_MOVE,
  NEKO_L_MOVE,
  NEKO_R_MOVE,
  NEKO_UL_MOVE,
  NEKO_UR_MOVE,
  NEKO_DL_MOVE,
  NEKO_DR_MOVE,
  NEKO_U_TOGI,    // 上の壁を引っ掻いている
  NEKO_D_TOGI,
  NEKO_L_TOGI,
  NEKO_R_TOGI,
  NEKO_STATE_COUNT
};

struct AnimationPattern {
  const uint8_t *tickEven;
  const uint8_t *tickOdd;
};

const AnimationPattern ANIMATION[NEKO_STATE_COUNT] = {
  { neko_mati2,    neko_mati2    },  // NEKO_STOP
  { neko_jare2,    neko_mati2    },  // NEKO_JARE
  { neko_kaki1,    neko_kaki2    },  // NEKO_KAKI
  { neko_mati3,    neko_mati3    },  // NEKO_AKUBI
  { neko_sleep1,   neko_sleep2   },  // NEKO_SLEEP
  { neko_awake,    neko_awake    },  // NEKO_AWAKE
  { neko_up1,      neko_up2      },  // NEKO_U_MOVE
  { neko_down1,    neko_down2    },  // NEKO_D_MOVE
  { neko_left1,    neko_left2    },  // NEKO_L_MOVE
  { neko_right1,   neko_right2   },  // NEKO_R_MOVE
  { neko_upleft1,  neko_upleft2  },  // NEKO_UL_MOVE
  { neko_upright1, neko_upright2 },  // NEKO_UR_MOVE
  { neko_dwleft1,  neko_dwleft2  },  // NEKO_DL_MOVE
  { neko_dwright1, neko_dwright2 },  // NEKO_DR_MOVE
  { neko_utogi1,   neko_utogi2   },  // NEKO_U_TOGI
  { neko_dtogi1,   neko_dtogi2   },  // NEKO_D_TOGI
  { neko_ltogi1,   neko_ltogi2   },  // NEKO_L_TOGI
  { neko_rtogi1,   neko_rtogi2   },  // NEKO_R_TOGI
};

// ---------------------------------------------------------------
// 保存データ
// ---------------------------------------------------------------
const uint32_t SETTINGS_MAGIC = 0x4E454B4F;  // "NEKO"
const uint16_t SETTINGS_VERSION = 2;  // 2: 白黒反転を既定に変更 (古い保存データは読み捨てる)

struct Settings {
  uint32_t magic;
  uint16_t version;
  uint8_t  inverted;
  uint8_t  reserved;
  float    zeroX, zeroY, zeroZ;   // ゼロ位置の重力方向 (単位ベクトル)
};

// ---------------------------------------------------------------
// グローバル変数
// ---------------------------------------------------------------
Adafruit_SSD1306 display(SCREEN_W, SCREEN_H, &Wire, -1);

Settings settings;

NekoState nekoState = NEKO_STOP;
uint32_t nekoStateStartedAt = 0;    // 今の状態に入った時刻 (ms)
float nekoX = 0, nekoY = 0;         // 世界座標 (猫の左上)
float nekoMoveDx = 0, nekoMoveDy = 0; // 直前の移動方向 (壁判定に使う)

// 傾き
bool  mpuOk = false;
float accX = 0, accY = 0, accZ = 1; // 平滑化した重力方向 (単位ベクトル)
bool  tilted = false;
float tiltScreenX = 0, tiltScreenY = 0;  // 画面座標系の傾き (下り方向)

// ボタン
bool     buttonStable = false;      // true = 押されている
bool     buttonLastRaw = false;
uint32_t buttonChangedAt = 0;
uint32_t buttonPressedAt = 0;
bool     longPressHandled = false;

uint32_t lastFrameAt = 0;

const float SIN_PI_PER_8        = sinf(M_PI / 8.0f);
const float SIN_PI_PER_8_TIMES3 = sinf(M_PI / 8.0f * 3.0f);

// ---------------------------------------------------------------
// MPU6050
// ---------------------------------------------------------------
void mpuWrite(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MPU6050_ADDR);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}

bool mpuBegin() {
  Wire.beginTransmission(MPU6050_ADDR);
  if (Wire.endTransmission() != 0) {
    return false;
  }
  mpuWrite(0x6B, 0x00);  // PWR_MGMT_1: スリープ解除
  delay(10);
  mpuWrite(0x1A, 0x03);  // CONFIG: DLPF 約 44Hz
  mpuWrite(0x1C, 0x00);  // ACCEL_CONFIG: ±2g
  return true;
}

// 重力方向を単位ベクトルで読む。失敗したら false
bool mpuReadAccel(float &x, float &y, float &z) {
  Wire.beginTransmission(MPU6050_ADDR);
  Wire.write(0x3B);  // ACCEL_XOUT_H
  if (Wire.endTransmission(false) != 0) {
    return false;
  }
  if (Wire.requestFrom((int)MPU6050_ADDR, 6) != 6) {
    return false;
  }
  int16_t rx = (Wire.read() << 8) | Wire.read();
  int16_t ry = (Wire.read() << 8) | Wire.read();
  int16_t rz = (Wire.read() << 8) | Wire.read();
  float fx = rx, fy = ry, fz = rz;
  float len = sqrtf(fx * fx + fy * fy + fz * fz);
  if (len < 1.0f) {
    return false;
  }
  x = fx / len;
  y = fy / len;
  z = fz / len;
  return true;
}

void normalize(float &x, float &y, float &z) {
  float len = sqrtf(x * x + y * y + z * z);
  if (len > 0.0f) {
    x /= len;
    y /= len;
    z /= len;
  }
}

// ゼロ位置用に、少し時間をかけて平均をとる
bool mpuReadAverage(float &x, float &y, float &z) {
  float sx = 0, sy = 0, sz = 0;
  int n = 0;
  for (int i = 0; i < 16; i++) {
    float ax, ay, az;
    if (mpuReadAccel(ax, ay, az)) {
      sx += ax;
      sy += ay;
      sz += az;
      n++;
    }
    delay(5);
  }
  if (n == 0) {
    return false;
  }
  x = sx;
  y = sy;
  z = sz;
  normalize(x, y, z);
  return true;
}

// ゼロ位置から見た傾きを求める。
// ゼロ位置の重力方向 (zx, zy, zz) が +Z に重なるように回転させてから、重力方向 (ax, ay, az) の X、Y を取り出す。
// 単純に X、Y の差をとると、立てて持った姿勢をゼロ位置にしたとき、手前と奥のどちらに傾けても同じ向きになる。
void tiltFromZero(float ax, float ay, float az, float zx, float zy, float zz, float &x, float &y) {
  float d = 1.0f + zz;
  if (d < 1e-3f) {  // 画面が真下を向いたゼロ位置では回転が決まらないので、差で代用する
    x = ax - zx;
    y = ay - zy;
    return;
  }
  float k = (ax * zx + ay * zy + az * zz + az) / d;
  x = ax - k * zx;
  y = ay - k * zy;
}

// 傾きを更新する (1 コマに 1 回)
void updateTilt() {
  if (!mpuOk) {
    tilted = false;
    return;
  }
  float ax, ay, az;
  if (!mpuReadAccel(ax, ay, az)) {
    return;
  }
  accX += (ax - accX) * ACCEL_SMOOTHING;
  accY += (ay - accY) * ACCEL_SMOOTHING;
  accZ += (az - accZ) * ACCEL_SMOOTHING;
  normalize(accX, accY, accZ);

  // ゼロ位置からの傾き角
  float dot = accX * settings.zeroX + accY * settings.zeroY + accZ * settings.zeroZ;
  dot = constrain(dot, -1.0f, 1.0f);
  float angleDeg = acosf(dot) * 180.0f / M_PI;

  if (tilted) {
    tilted = angleDeg > TILT_OFF_DEG;
  } else {
    tilted = angleDeg > TILT_ON_DEG;
  }

  // 傾いた方向。重力方向の変化の逆向きが「下り」になる。
  float dx, dy;
  tiltFromZero(accX, accY, accZ, settings.zeroX, settings.zeroY, settings.zeroZ, dx, dy);
  dx = -dx;
  dy = -dy;
  if (TILT_SWAP_XY) {
    float t = dx;
    dx = dy;
    dy = t;
  }
  // センサーの +Y は画面の上、画面座標の +Y は下
  float sx = dx;
  float sy = -dy;
  if (TILT_INVERT_X) sx = -sx;
  if (TILT_INVERT_Y) sy = -sy;
  tiltScreenX = sx;
  tiltScreenY = sy;
}

// ---------------------------------------------------------------
// 設定の保存
// ---------------------------------------------------------------
void saveSettings() {
  EEPROM.put(0, settings);
  EEPROM.commit();
}

bool loadSettings() {
  EEPROM.get(0, settings);
  if (settings.magic != SETTINGS_MAGIC || settings.version != SETTINGS_VERSION) {
    return false;
  }
  if (!isfinite(settings.zeroX) || !isfinite(settings.zeroY) || !isfinite(settings.zeroZ)) {
    return false;
  }
  normalize(settings.zeroX, settings.zeroY, settings.zeroZ);
  return true;
}

// ---------------------------------------------------------------
// 猫 (xneko の処理をもとにしている)
// ---------------------------------------------------------------
void setNekoState(NekoState state) {
  nekoStateStartedAt = millis();
  nekoState = state;
}

uint32_t nekoStateElapsed() {
  return millis() - nekoStateStartedAt;
}

void resetNeko() {
  nekoX = (WORLD_W - BITMAP_W) / 2;
  nekoY = (WORLD_H - BITMAP_H) / 2;
  nekoMoveDx = 0;
  nekoMoveDy = 0;
  setNekoState(NEKO_STOP);
}

// 傾きから移動方向 (単位ベクトル) を求める。水平なら false
bool tiltDirection(float &ux, float &uy) {
  ux = 0;
  uy = 0;
  if (!tilted) {
    return false;
  }
  float len = sqrtf(tiltScreenX * tiltScreenX + tiltScreenY * tiltScreenY);
  if (len < 1e-6f) {
    return false;
  }
  ux = tiltScreenX / len;
  uy = tiltScreenY / len;
  return true;
}

// 移動方向から状態を決める (xneko の NekoDirection と同じ判定)
NekoState directionState(float dx, float dy) {
  if (dx == 0 && dy == 0) {
    return NEKO_STOP;
  }
  float largeX = dx;
  float largeY = -dy;
  float sinTheta = largeY / sqrtf(largeX * largeX + largeY * largeY);

  if (dx > 0) {
    if (sinTheta > SIN_PI_PER_8_TIMES3) return NEKO_U_MOVE;
    if (sinTheta > SIN_PI_PER_8)        return NEKO_UR_MOVE;
    if (sinTheta > -SIN_PI_PER_8)       return NEKO_R_MOVE;
    if (sinTheta > -SIN_PI_PER_8_TIMES3) return NEKO_DR_MOVE;
    return NEKO_D_MOVE;
  } else {
    if (sinTheta > SIN_PI_PER_8_TIMES3) return NEKO_U_MOVE;
    if (sinTheta > SIN_PI_PER_8)        return NEKO_UL_MOVE;
    if (sinTheta > -SIN_PI_PER_8)       return NEKO_L_MOVE;
    if (sinTheta > -SIN_PI_PER_8_TIMES3) return NEKO_DL_MOVE;
    return NEKO_D_MOVE;
  }
}

bool isMoveState(NekoState s) {
  return s >= NEKO_U_MOVE && s <= NEKO_DR_MOVE;
}

void nekoDirection(float dx, float dy) {
  NekoState newState = directionState(dx, dy);
  if (nekoState == newState) {
    return;
  }
  if (isMoveState(nekoState) && isMoveState(newState)) {
    nekoState = newState;  // 走りながら向きを変えるときは、絵の切り替えの周期を保つ
  } else {
    setNekoState(newState);
  }
}

// 直前の移動方向の壁に接していれば、その壁を引っ掻く状態を返す
bool wallTogiState(NekoState &state) {
  if (nekoMoveDx < 0 && nekoX <= 0) {
    state = NEKO_L_TOGI;
  } else if (nekoMoveDx > 0 && nekoX >= WORLD_W - BITMAP_W) {
    state = NEKO_R_TOGI;
  } else if (nekoMoveDy < 0 && nekoY <= 0) {
    state = NEKO_U_TOGI;
  } else if (nekoMoveDy > 0 && nekoY >= WORLD_H - BITMAP_H) {
    state = NEKO_D_TOGI;
  } else {
    return false;
  }
  return true;
}

// FRAME_MS ごとに呼ぶ。dt は前回からの経過時間 (秒)
void nekoThink(float dt) {
  float ux, uy;
  bool moving = tiltDirection(ux, uy);
  uint32_t elapsed = nekoStateElapsed();

  switch (nekoState) {
    case NEKO_STOP:
      if (moving) { setNekoState(NEKO_AWAKE); break; }
      if (elapsed < NEKO_STOP_MS) break;
      setNekoState(NEKO_JARE);
      break;

    case NEKO_JARE:
      if (moving) { setNekoState(NEKO_AWAKE); break; }
      if (elapsed < NEKO_JARE_MS) break;
      setNekoState(NEKO_KAKI);
      break;

    case NEKO_KAKI:
      if (moving) { setNekoState(NEKO_AWAKE); break; }
      if (elapsed < NEKO_KAKI_MS) break;
      setNekoState(NEKO_AKUBI);
      break;

    case NEKO_AKUBI:
      if (moving) { setNekoState(NEKO_AWAKE); break; }
      if (elapsed < NEKO_AKUBI_MS) break;
      setNekoState(NEKO_SLEEP);
      break;

    case NEKO_SLEEP:
      if (moving) { setNekoState(NEKO_AWAKE); break; }
      break;

    case NEKO_AWAKE:
      if (elapsed < NEKO_AWAKE_MS) break;
      nekoDirection(ux, uy);
      break;

    case NEKO_U_MOVE:
    case NEKO_D_MOVE:
    case NEKO_L_MOVE:
    case NEKO_R_MOVE:
    case NEKO_UL_MOVE:
    case NEKO_UR_MOVE:
    case NEKO_DL_MOVE:
    case NEKO_DR_MOVE:
      if (!moving) {
        // 水平に戻った: 壁際ならカリカリ、そうでなければその場でお座り
        NekoState togi;
        if (wallTogiState(togi)) {
          setNekoState(togi);
        } else {
          setNekoState(NEKO_STOP);
        }
        break;
      }
      // 傾いている間は走り続ける。壁に着いたら壁際で走るアニメーションを続ける
      nekoMoveDx = ux;
      nekoMoveDy = uy;
      nekoX = constrain(nekoX + ux * NEKO_SPEED_PX_PER_SEC * dt, 0.0f, (float)(WORLD_W - BITMAP_W));
      nekoY = constrain(nekoY + uy * NEKO_SPEED_PX_PER_SEC * dt, 0.0f, (float)(WORLD_H - BITMAP_H));
      nekoDirection(ux, uy);
      break;

    case NEKO_U_TOGI:
    case NEKO_D_TOGI:
    case NEKO_L_TOGI:
    case NEKO_R_TOGI:
      if (moving) { setNekoState(NEKO_AWAKE); break; }
      if (elapsed < NEKO_TOGI_MS) break;
      setNekoState(NEKO_KAKI);
      break;

    default:
      setNekoState(NEKO_STOP);
      break;
  }
}

// ---------------------------------------------------------------
// 描画
// ---------------------------------------------------------------
void drawWorld() {
  // 猫が画面中央に来るように世界を覗く
  int catScreenX = (SCREEN_W - BITMAP_W) / 2;
  int catScreenY = (SCREEN_H - BITMAP_H) / 2;
  int viewX = (int)lroundf(nekoX) - catScreenX;
  int viewY = (int)lroundf(nekoY) - catScreenY;

  // 世界の外を線と同じ色で塗りつぶし、猫が動ける範囲だけを背景色にする
  display.fillScreen(SSD1306_WHITE);
  display.fillRect(-viewX, -viewY, WORLD_W, WORLD_H, SSD1306_BLACK);

  // 猫 (xneko と同じく、寝ているときだけ絵の切り替えをゆっくりにする)
  const AnimationPattern &pat = ANIMATION[nekoState];
  uint32_t animFrame = nekoStateElapsed() / ANIM_FRAME_MS;
  if (nekoState == NEKO_SLEEP) {
    animFrame /= SLEEP_ANIM_FRAMES;
  }
  const uint8_t *bits = (animFrame % 2 == 0) ? pat.tickEven : pat.tickOdd;
  display.drawXBitmap(catScreenX, catScreenY, bits, BITMAP_W, BITMAP_H, SSD1306_WHITE);

  display.display();
}

// ---------------------------------------------------------------
// ボタン
// ---------------------------------------------------------------
void onButtonClick() {
  float x, y, z;
  if (mpuOk && mpuReadAverage(x, y, z)) {
    settings.zeroX = x;
    settings.zeroY = y;
    settings.zeroZ = z;
    accX = x;
    accY = y;
    accZ = z;
    tilted = false;
    saveSettings();
  }
  resetNeko();
  Serial.println("click: zero position reset");
}

void onButtonLongPress() {
  settings.inverted = settings.inverted ? 0 : 1;
  display.invertDisplay(settings.inverted);
  saveSettings();
  Serial.println(settings.inverted ? "long press: inverted" : "long press: normal");
}

void updateButton() {
  uint32_t now = millis();
  bool raw = digitalRead(PIN_BUTTON) == LOW;
  if (raw != buttonLastRaw) {
    buttonLastRaw = raw;
    buttonChangedAt = now;
  }
  if (raw != buttonStable && now - buttonChangedAt >= BUTTON_DEBOUNCE_MS) {
    buttonStable = raw;
    if (buttonStable) {
      buttonPressedAt = now;
      longPressHandled = false;
    } else if (!longPressHandled) {
      onButtonClick();
    }
  }
  if (buttonStable && !longPressHandled && now - buttonPressedAt >= BUTTON_LONGPRESS_MS) {
    longPressHandled = true;
    onButtonLongPress();
  }
}

// ---------------------------------------------------------------
// setup / loop
// ---------------------------------------------------------------
void setup() {
  Serial.begin(115200);

  pinMode(PIN_BUTTON, INPUT_PULLUP);

  Wire.setSDA(PIN_I2C_SDA);
  Wire.setSCL(PIN_I2C_SCL);
  Wire.begin();
  Wire.setClock(400000);

  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("SSD1306 not found");
  }

  mpuOk = mpuBegin();
  if (!mpuOk) {
    Serial.println("MPU6050 not found");
  }

  EEPROM.begin(256);
  if (!loadSettings()) {
    // 保存データが無ければ、起動時の姿勢をゼロ位置にする (保存はしない)
    settings.magic = SETTINGS_MAGIC;
    settings.version = SETTINGS_VERSION;
    settings.inverted = DEFAULT_INVERTED ? 1 : 0;
    settings.reserved = 0;
    settings.zeroX = 0;
    settings.zeroY = 0;
    settings.zeroZ = 1;
    float x, y, z;
    if (mpuOk && mpuReadAverage(x, y, z)) {
      settings.zeroX = x;
      settings.zeroY = y;
      settings.zeroZ = z;
    }
  }
  accX = settings.zeroX;
  accY = settings.zeroY;
  accZ = settings.zeroZ;

  display.invertDisplay(settings.inverted);

  resetNeko();
  drawWorld();
  lastFrameAt = millis();
}

void loop() {
  updateButton();

  uint32_t now = millis();
  uint32_t delta = now - lastFrameAt;
  if (delta >= FRAME_MS) {
    lastFrameAt = now;
    float dt = min(delta, (uint32_t)(FRAME_MS * 4)) / 1000.0f;  // 大きく遅れても飛びすぎないように
    updateTilt();
    nekoThink(dt);
    drawWorld();
  }
}
