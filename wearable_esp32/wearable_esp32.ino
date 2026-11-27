// =====================================================================
//  Wearable ESP32 - firmware v4 (refatorado a partir da v3)
//
//  Principais mudancas em relacao a v3:
//   - MPU-6050 volta a usar os 3 eixos (g_force = |a|), faixa +-4 g, DLPF ligado
//   - Deteccao de queda em fases: queda livre -> impacto -> imobilidade
//   - Alerta tatil (motor) na fase de pre-queda; LED + alerta imediato no MQTT
//   - Leitura de sensores (MAX30102 + MPU) numa task propria (core 1), sem
//     depender do loop() nem do Serial/NTC/JSON; dono unico do barramento I2C
//   - Recuperacao do MAX30102 sem derrubar o MPU a cada 3 s (Wire.end() so
//     como ultimo recurso, apos varias falhas)
//   - Timestamp de cada amostra do MAX30102 reconstruido (BPM mais preciso)
//   - NTC com mediana em vez de media; offset de calibracao nomeado
//   - Alerta de queda em fila propria (nao se perde se a telemetria atrasar)
// =====================================================================
#include <Arduino.h>
#include <Wire.h>
#include <stdarg.h>
#include <math.h>
#include <algorithm>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include "MAX30105.h"
#include "heartRate.h"

// ------------------------- FLAGS -------------------------------------
#define ENABLE_MPU6050    1   // 0 = nenhuma comunicacao com o MPU-6050
#define ENABLE_NETWORK    1   // 0 = sem Wi-Fi/MQTT
#define ENABLE_NTC        1
#define MPU_IGNORE_X      0   // 1 = forca g_force so com Y e Z (fallback de diagnostico)
#define DEBUG_RAW_STREAM  0   // 1 = imprime "IR:..,RED:.." por amostra
#define NTC_ON_LOW_SIDE   0   // 0 = NTC no 3,3 V e Rref no GND; 1 = o inverso

#if ENABLE_NETWORK
  #include <WiFi.h>
  #include "PubSubClient.h"
  #if __has_include("secrets.h")
    #include "secrets.h"
  #else
    #include "secrets.example.h"
  #endif
#endif

// ------------------------- PINOS -------------------------------------
const int I2C_SDA_PIN = 21;
const int I2C_SCL_PIN = 22;
const uint32_t I2C_CLOCK_HZ = 100000;

// ATENCAO: GPIO12 e pino de strapping do ESP32 (MTDI). Botao pressionado em LOW
// no boot pode impedir a inicializacao. Se possivel, mude para 13/14/27/32.
const int BUTTON_PIN = 12;   // botao (pull-up) - cancela alerta de queda
const int LED_PIN    = 16;   // LED de alerta
const int MOTOR_PIN  = -1;   // motor vibratorio (via transistor/driver!). -1 = desativado
                             // <<< defina o GPIO real do motor aqui

// ------------------------- MPU-6050 ----------------------------------
const uint8_t MPU6050_ADDR_LOW     = 0x68;
const uint8_t MPU6050_ADDR_HIGH    = 0x69;
const uint8_t MPU6050_PWR_MGMT_1   = 0x6B;
const uint8_t MPU6050_CONFIG       = 0x1A;
const uint8_t MPU6050_ACCEL_CONFIG = 0x1C;
const uint8_t MPU6050_ACCEL_XOUT_H = 0x3B;
const uint8_t MPU6050_WHO_AM_I     = 0x75;
const uint8_t MPU_COMPATIBLE_DEVICE_ID_70 = 0x70;

const uint8_t MPU_ACCEL_FS_4G = 0x08;      // +-4 g
const float   MPU_LSB_PER_G   = 8192.0f;   // sensibilidade em +-4 g
const uint8_t MPU_DLPF_94HZ   = 0x02;      // banda do acelerometro ~94 Hz

const unsigned long MPU_READ_INTERVAL = 20;  // 50 Hz
const int X_SATURATED_SAMPLES_FAULT   = 50;  // ~1 s com X cravado => falha do eixo X

// ------------------------- Deteccao de queda -------------------------
// Fases: queda livre (g baixo) -> impacto (pico) -> imobilidade (g ~ 1, estavel).
// Ajuste com dados reais do usuario; comece por aqui.
const float FREEFALL_G              = 0.4f;   // g abaixo disso = queda livre
const int   FREEFALL_MIN_SAMPLES    = 5;      // 5 x 20 ms = 100 ms
const float IMPACT_G                = 2.5f;   // pico de impacto
const unsigned long IMPACT_WINDOW_MS = 1000;  // tempo maximo entre queda livre e impacto
const unsigned long SETTLE_MS        = 400;   // ignora o "quique" logo apos o impacto
const unsigned long STILL_WINDOW_MS  = 1500;  // janela de imobilidade
const float STILL_RANGE_G            = 0.30f; // (max-min) de g na janela
const float STILL_MEAN_TOL_G         = 0.30f; // |media - 1 g|

const unsigned long DEBOUNCE_DELAY = 50;

// ------------------------- Batch / estado compartilhado --------------
const int BATCH_SIZE = 60;   // 50 Hz x 1 s + folga

struct MpuSample {
  float ax, ay, az;   // ax = 0 quando X ignorado/defeituoso
  float g_force;
};

struct Shared {
  long  ir = 0, red = 0;
  float bpm = 0;
  int   avgBpm = 0;
  bool  maxOk = false, mpuOk = false;
  bool  activeFallAlert = false;   // alerta travado ate o botao
  bool  fallInWindow = false;      // queda confirmada na janela atual
  bool  xFault = false;            // eixo X cravado em fundo de escala
  MpuSample batch[BATCH_SIZE];
  int   n = 0;
  // estatisticas da janela de 1 s
  uint32_t maxSamples = 0;
  long  irMin = 0x7FFFFFFF, irMax = 0;
  uint32_t mpuN = 0;
  double sumAx = 0, sumAy = 0, sumAz = 0, sumG = 0;
};

static Shared shared;
static SemaphoreHandle_t dataMutex;
#define LOCK()   xSemaphoreTake(dataMutex, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(dataMutex)

// Copia o estado e zera os acumuladores da janela.
static void takeSnapshot(Shared &out) {
  LOCK();
  out = shared;
  shared.n = 0;
  shared.fallInWindow = false;
  shared.maxSamples = 0;
  shared.irMin = 0x7FFFFFFF;
  shared.irMax = 0;
  shared.mpuN = 0;
  shared.sumAx = shared.sumAy = shared.sumAz = shared.sumG = 0;
  UNLOCK();
}

// ------------------------- Rede / MQTT -------------------------------
#if ENABLE_NETWORK
#ifndef WEARABLE_MQTT_BROKER
#define WEARABLE_MQTT_BROKER "10.79.96.243"
#endif
const char *MQTT_BROKER = WEARABLE_MQTT_BROKER;
const uint16_t MQTT_PORT = 1883;
const char *MQTT_TOPIC = "wearable/finger/measurements";

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);
const size_t PAYLOAD_SIZE = 2560;
struct TelemetryMessage { char payload[PAYLOAD_SIZE]; };
struct AlertMessage { float minG; float peakG; uint32_t uptimeMs; };
static QueueHandle_t telemetryQueue;
static QueueHandle_t alertQueue;
static QueueHandle_t cancelQueue;

volatile bool netWifiOk = false, netMqttOk = false;
volatile uint32_t netPublishOk = 0, netPublishFail = 0;
volatile int netMqttState = 0;
unsigned long lastWifiConnectionAttempt = 0;
unsigned long lastMqttConnectionAttempt = 0;
const unsigned long WIFI_RECONNECT_INTERVAL = 10000;
const unsigned long MQTT_RECONNECT_INTERVAL = 5000;
#endif

// ------------------------- NTC 20k (alimentado em 3,3 V) -------------
const int   adcPin         = 34;        // ADC1_CH6
const float R_REF          = 20000.0f;
const float NOMINAL_R      = 20000.0f;
const float NOMINAL_T      = 25.0f;
const float B_COEFFICIENT  = 3950.0f;
const float V_SUPPLY       = 3.3f;
const int   ADC_OVERSAMPLE = 16;
const float TEMP_OFFSET_C  = 6.0f;      // calibre contra um termometro de referencia
float currentTempC = 0.0f;
bool  validTempRead = false;
float lastNtcMv = 0.0f, lastNtcOhm = 0.0f;

// ------------------------- MAX30102 ----------------------------------
MAX30105 particleSensor;
const uint8_t MAX_ADDR = 0x57;
const byte  RATE_SIZE = 4;
byte  rates[RATE_SIZE];
byte  rateSpot = 0, rateCount = 0;
unsigned long lastBeat = 0;
float beatsPerMinute = 0;
int   beatAvg = 0;
long  currentIrValue = 0, currentRedValue = 0;
unsigned long beatCountTotal = 0;
unsigned long lastMaxReadTime = 0, lastMaxPoll = 0, lastMaxInitAttempt = 0;
int   maxFailCount = 0;

const unsigned long MAX_POLL_INTERVAL   = 25;   // FIFO de 32 amostras / 100 sps = 320 ms de folga
const unsigned long MAX_SAMPLE_PERIOD_MS = 10;  // 100 amostras/s efetivas (400 sps, avg 4)
const unsigned long MAX_RETRY_MS        = 3000;
const int           MAX_FAILS_BEFORE_BUS_RESET = 5;

// Limiar de dedo: ajuste olhando IR sem dedo x com dedo no log [MAX].
const long FINGER_IR_THRESHOLD = 20000;
const long ADC18_SATURATION    = 262143;
const byte LED_AMP_IR  = 0x1F;   // se IR com dedo ficar baixo, tente 0x3F
const byte LED_AMP_RED = 0x0A;

const unsigned long REPORT_INTERVAL = 1000;

// Estado das tasks de sensores (so acessado pela sensorTask)
static bool maxOk = false;
static bool mpuOk = false;

// =====================================================================
//  I2C helpers
// =====================================================================
bool readReg8(uint8_t address, uint8_t reg, uint8_t &value) {
  Wire.beginTransmission(address);
  Wire.write(reg);
  if (Wire.endTransmission() != 0 || Wire.requestFrom(address, (uint8_t)1) != 1) return false;
  value = Wire.read();
  return true;
}

bool writeReg8(uint8_t address, uint8_t reg, uint8_t value) {
  Wire.beginTransmission(address);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

// Libera o barramento so se algum escravo estiver segurando o SDA em LOW.
void i2cBusRecovery() {
  pinMode(I2C_SDA_PIN, INPUT_PULLUP);
  pinMode(I2C_SCL_PIN, INPUT_PULLUP);
  delayMicroseconds(10);
  if (digitalRead(I2C_SDA_PIN) == HIGH) return;   // barramento livre

  pinMode(I2C_SCL_PIN, OUTPUT);
  for (int i = 0; i < 9 && digitalRead(I2C_SDA_PIN) == LOW; i++) {
    digitalWrite(I2C_SCL_PIN, LOW);  delayMicroseconds(5);
    digitalWrite(I2C_SCL_PIN, HIGH); delayMicroseconds(5);
  }
  // condicao de STOP
  pinMode(I2C_SDA_PIN, OUTPUT);
  digitalWrite(I2C_SDA_PIN, LOW);  delayMicroseconds(5);
  digitalWrite(I2C_SCL_PIN, HIGH); delayMicroseconds(5);
  digitalWrite(I2C_SDA_PIN, HIGH); delayMicroseconds(5);
  // devolve os pinos ao Wire
  pinMode(I2C_SDA_PIN, INPUT_PULLUP);
  pinMode(I2C_SCL_PIN, INPUT_PULLUP);
}

void startI2C() {
  i2cBusRecovery();
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN, I2C_CLOCK_HZ);
  Wire.setTimeOut(50);
}

void scanI2CBus() {
  int found = 0;
  Serial.print("[I2C] dispositivos:");
  for (uint8_t address = 1; address < 127; address++) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() == 0) {
      Serial.printf(" 0x%02X", address);
      found++;
    }
  }
  if (found == 0) Serial.print(" nenhum");
  Serial.println("   (esperado: 0x57 MAX30102, 0x68 MPU)");
}

static void publishStatusFlags() {
  LOCK();
  shared.maxOk = maxOk;
  shared.mpuOk = mpuOk;
  UNLOCK();
}

// =====================================================================
//  MAX30102
// =====================================================================
bool probeMax30102() {
  Serial.printf("[PROBE] repouso: SDA=%s SCL=%s (ambos devem estar HIGH)\n",
                digitalRead(I2C_SDA_PIN) ? "HIGH" : "LOW",
                digitalRead(I2C_SCL_PIN) ? "HIGH" : "LOW");
  Wire.beginTransmission(MAX_ADDR);
  uint8_t err = Wire.endTransmission();
  if (err != 0) {
    const char *desc = err == 2 ? "NACK no endereco: nenhum dispositivo respondeu em 0x57"
                     : err == 3 ? "NACK nos dados"
                     : err == 5 ? "TIMEOUT: SDA/SCL presos em LOW"
                                : "erro desconhecido";
    Serial.printf("[PROBE] 0x57 endTransmission=%u -> %s\n", err, desc);
    return false;
  }
  uint8_t id = 0xFF;
  readReg8(MAX_ADDR, 0xFF, id);
  Serial.printf("[PROBE] 0x57 respondeu (ACK). PART_ID=0x%02X (esperado 0x15)\n", id);
  return id == 0x15;
}

void dumpMaxRegisters() {
  uint8_t wr = 0xEE, ovf = 0xEE, rd = 0xEE, fifoCfg = 0xEE, mode = 0xEE, spo2 = 0xEE, ledR = 0xEE, ledIR = 0xEE;
  readReg8(MAX_ADDR, 0x04, wr);
  readReg8(MAX_ADDR, 0x05, ovf);
  readReg8(MAX_ADDR, 0x06, rd);
  readReg8(MAX_ADDR, 0x08, fifoCfg);
  readReg8(MAX_ADDR, 0x09, mode);
  readReg8(MAX_ADDR, 0x0A, spo2);
  readReg8(MAX_ADDR, 0x0C, ledR);
  readReg8(MAX_ADDR, 0x0D, ledIR);
  Serial.printf("[MAXREG] WR=%02X OVF=%02X RD=%02X FIFOCFG=%02X MODE=%02X SPO2=%02X LED_RED=%02X LED_IR=%02X\n",
                wr, ovf, rd, fifoCfg, mode, spo2, ledR, ledIR);
  Serial.println("[MAXREG] esperado: MODE=03 SPO2=2F LED_RED=0A LED_IR=1F; WR deve avancar (EE = falha de leitura I2C)");
}

void resetBpmState() {
  beatsPerMinute = 0; beatAvg = 0; rateCount = 0; rateSpot = 0; lastBeat = 0;
}

bool initMax30102() {
  if (!probeMax30102() || !particleSensor.begin(Wire, I2C_CLOCK_HZ)) {
    Serial.println("[MAX] ERRO: init falhou (veja [PROBE]; verifique VIN/GND/SDA/SCL).");
    return false;
  }
  // begin() da biblioteca chama Wire.begin()/setClock() por dentro: reafirma nossos parametros.
  Wire.setClock(I2C_CLOCK_HZ);
  Wire.setTimeOut(50);

  particleSensor.setup(LED_AMP_IR, 4, 2, 400, 411, 4096);
  particleSensor.setPulseAmplitudeIR(LED_AMP_IR);
  particleSensor.setPulseAmplitudeRed(LED_AMP_RED);
  Serial.printf("[MAX] OK. PartID=0x%02X Rev=0x%02X\n", particleSensor.readPartID(), particleSensor.getRevisionID());
  Serial.printf("[MAX] cfg: LED_IR=0x%02X LED_RED=0x%02X avg=4 modo=RED+IR 400sps(=100/s) pw=411us(18 bit) faixa=4096nA\n",
                LED_AMP_IR, LED_AMP_RED);
  delay(50);
  dumpMaxRegisters();
  resetBpmState();
  lastMaxReadTime = millis();
  return true;
}

// Retorna false se o sensor parou de entregar amostras.
static bool processMax30102(unsigned long now) {
  if (now - lastMaxPoll < MAX_POLL_INTERVAL) return true;
  lastMaxPoll = now;

  particleSensor.check();
  int n = particleSensor.available();
  uint32_t cnt = 0;
  long mn = 0x7FFFFFFF, mx = 0;

  for (int i = 0; i < n; i++) {
    // Reconstroi o instante de cada amostra (todas chegam juntas no poll).
    unsigned long t = now - (unsigned long)(n - 1 - i) * MAX_SAMPLE_PERIOD_MS;
    currentRedValue = particleSensor.getFIFORed();
    currentIrValue  = particleSensor.getFIFOIR();
    particleSensor.nextSample();
    cnt++;
    if (currentIrValue < mn) mn = currentIrValue;
    if (currentIrValue > mx) mx = currentIrValue;
#if DEBUG_RAW_STREAM
    Serial.printf("IR:%ld,RED:%ld\n", currentIrValue, currentRedValue);
#endif

    bool beat = checkForBeat(currentIrValue);   // sempre alimenta o filtro
    if (currentIrValue < FINGER_IR_THRESHOLD) {
      resetBpmState();
    } else if (beat) {
      bool hadPreviousBeat = lastBeat != 0;
      unsigned long delta = t - lastBeat;
      lastBeat = t;
      float candidateBpm = delta ? 60000.0f / delta : 0.0f;
      if (hadPreviousBeat && candidateBpm < 255 && candidateBpm > 20) {
        beatsPerMinute = candidateBpm;
        rates[rateSpot++] = (byte)beatsPerMinute;
        rateSpot %= RATE_SIZE;
        if (rateCount < RATE_SIZE) rateCount++;
        beatAvg = 0;
        for (byte x = 0; x < rateCount; x++) beatAvg += rates[x];
        beatAvg /= rateCount;
        beatCountTotal++;
        Serial.printf("[BEAT] #%lu delta=%lu ms inst=%.1f bpm media(%u)=%d bpm\n",
                      beatCountTotal, delta, beatsPerMinute, rateCount, beatAvg);
      }
    }
  }
  if (cnt) lastMaxReadTime = now;

  bool alive = (now - lastMaxReadTime) <= 2000;
  if (!alive) {
    currentIrValue = 0;
    currentRedValue = 0;
    resetBpmState();
    Serial.println("[MAX] sem amostras ha 2 s; tentando recuperar.");
    dumpMaxRegisters();
  }
  if (lastBeat && now - lastBeat > 3000) resetBpmState();

  LOCK();
  shared.ir = currentIrValue;
  shared.red = currentRedValue;
  shared.bpm = beatsPerMinute;
  shared.avgBpm = beatAvg;
  if (cnt) {
    shared.maxSamples += cnt;
    if (mn < shared.irMin) shared.irMin = mn;
    if (mx > shared.irMax) shared.irMax = mx;
  }
  UNLOCK();
  return alive;
}

// Recupera so o MAX30102; o barramento inteiro so e reiniciado apos varias falhas.
static void maxRecoveryStep(unsigned long now) {
  if (now - lastMaxInitAttempt < MAX_RETRY_MS) return;
  lastMaxInitAttempt = now;
  Serial.println("[MAX] tentando (re)inicializar...");
  if (++maxFailCount >= MAX_FAILS_BEFORE_BUS_RESET) {
    Serial.println("[I2C] varias falhas seguidas: reiniciando o barramento.");
    Wire.end();
    startI2C();
    maxFailCount = 0;
    mpuOk = false;   // MPU precisa reinicializar depois do Wire.end()
  }
  maxOk = initMax30102();
  if (maxOk) maxFailCount = 0;
  publishStatusFlags();
}

// =====================================================================
//  NTC
// =====================================================================
void readNtcTemperature() {
#if ENABLE_NTC
  analogSetPinAttenuation(adcPin, ADC_11db);
  uint32_t samples[ADC_OVERSAMPLE];
  for (int i = 0; i < ADC_OVERSAMPLE; i++) samples[i] = analogReadMilliVolts(adcPin);
  std::sort(samples, samples + ADC_OVERSAMPLE);
  float mv = 0.5f * (samples[ADC_OVERSAMPLE / 2 - 1] + samples[ADC_OVERSAMPLE / 2]);  // mediana
  lastNtcMv = mv;
  float v = mv / 1000.0f;
  if (v > 0.1f && v < 3.05f) {
#if NTC_ON_LOW_SIDE
    float rNtc = R_REF * v / (V_SUPPLY - v);
#else
    float rNtc = R_REF * ((V_SUPPLY / v) - 1.0f);
#endif
    if (rNtc > 0.0f) {
      lastNtcOhm = rNtc;
      float tK = 1.0f / ((1.0f / (NOMINAL_T + 273.15f)) + (logf(rNtc / NOMINAL_R) / B_COEFFICIENT));
      currentTempC = tK - 273.15f + TEMP_OFFSET_C;
      validTempRead = true;
      return;
    }
  }
#endif
  validTempRead = false;
}

// =====================================================================
//  MPU-6050 + deteccao de queda
// =====================================================================
#if ENABLE_MPU6050
static uint8_t mpu6050Address = MPU6050_ADDR_LOW;
static unsigned long lastMpuInitAttempt = 0;
static unsigned long lastMpuReadTime = 0;
static int xSaturatedCount = 0;
static bool xFault = false;
static bool activeFallAlert = false;

static bool isMpuId(uint8_t id) {
  return id == MPU6050_ADDR_LOW || id == MPU6050_ADDR_HIGH || id == MPU_COMPATIBLE_DEVICE_ID_70;
}

bool findMPU6050() {
  const uint8_t addresses[] = {MPU6050_ADDR_LOW, MPU6050_ADDR_HIGH};
  for (uint8_t address : addresses) {
    uint8_t whoAmI = 0;
    if (readReg8(address, MPU6050_WHO_AM_I, whoAmI))
      Serial.printf("[MPU] 0x%02X WHO_AM_I=0x%02X\n", address, whoAmI);
    if (isMpuId(whoAmI)) { mpu6050Address = address; return true; }
  }
  return false;
}

bool initMPU6050() {
  if (!findMPU6050()) return false;
  if (!writeReg8(mpu6050Address, MPU6050_PWR_MGMT_1, 0x01)) return false;   // acorda, clock PLL
  delay(10);
  writeReg8(mpu6050Address, MPU6050_CONFIG, MPU_DLPF_94HZ);
  // +-4 g e SEM bits de self-test
  writeReg8(mpu6050Address, MPU6050_ACCEL_CONFIG, MPU_ACCEL_FS_4G);
  uint8_t cfg = 0xEE;
  readReg8(mpu6050Address, MPU6050_ACCEL_CONFIG, cfg);
  Serial.printf("[MPU] ACCEL_CONFIG=0x%02X (esperado 0x%02X)\n", cfg, MPU_ACCEL_FS_4G);
  if (cfg != MPU_ACCEL_FS_4G) return false;
  xSaturatedCount = 0;
  xFault = false;
  return true;
}

static int16_t readInt16BE() {   // ordem explicita: hi depois lo
  uint8_t hi = Wire.read();
  uint8_t lo = Wire.read();
  return (int16_t)(((uint16_t)hi << 8) | lo);
}

// Le so o acelerometro (6 bytes) - menos tempo de barramento que os 14 bytes.
static bool readSingleMPUSample(MpuSample &s, float &rawAxG) {
  Wire.beginTransmission(mpu6050Address);
  Wire.write(MPU6050_ACCEL_XOUT_H);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom(mpu6050Address, (uint8_t)6) != 6) {
    while (Wire.available()) Wire.read();
    return false;
  }
  int16_t rawAx = readInt16BE();
  int16_t rawAy = readInt16BE();
  int16_t rawAz = readInt16BE();

  // Eixo X cravado em fundo de escala (-32768 / 32767) por ~1 s = defeito de eixo/leitura.
  if (rawAx == -32768 || rawAx == 32767) xSaturatedCount++; else xSaturatedCount = 0;
  bool nowFault = xSaturatedCount >= X_SATURATED_SAMPLES_FAULT;
  if (nowFault && !xFault)
    Serial.println("[MPU] AVISO: eixo X cravado em fundo de escala; usando so Y e Z (queda menos confiavel).");
  xFault = nowFault;

  float ax = rawAx / MPU_LSB_PER_G;
  float ay = rawAy / MPU_LSB_PER_G;
  float az = rawAz / MPU_LSB_PER_G;
  rawAxG = ax;

  if (MPU_IGNORE_X || xFault) {
    s.ax = 0.0f;
    s.g_force = sqrtf(ay * ay + az * az);
  } else {
    s.ax = ax;
    s.g_force = sqrtf(ax * ax + ay * ay + az * az);
  }
  s.ay = ay;
  s.az = az;
  return true;
}

// ---- Maquina de estados de queda ------------------------------------
enum FallPhase : uint8_t { FALL_IDLE, FALL_WAIT_IMPACT, FALL_SETTLE, FALL_WAIT_STILL };

struct FallDetector {
  FallPhase phase = FALL_IDLE;
  int ffCount = 0;
  unsigned long t0 = 0;
  float minG = 99.0f, peakG = 0.0f;           // da fase atual
  float stillMin = 99.0f, stillMax = 0.0f;
  double stillSum = 0; int stillN = 0;
  float evMinG = 0, evPeakG = 0;              // do ultimo evento confirmado

  void reset() { phase = FALL_IDLE; ffCount = 0; minG = 99.0f; peakG = 0.0f; }
  bool preFall() const { return phase == FALL_WAIT_IMPACT; }

  // true quando uma queda e confirmada
  bool update(float g, unsigned long now) {
    switch (phase) {
      case FALL_IDLE:
        if (g < FREEFALL_G) {
          if (g < minG) minG = g;
          if (++ffCount >= FREEFALL_MIN_SAMPLES) { phase = FALL_WAIT_IMPACT; t0 = now; peakG = 0.0f; }
        } else { ffCount = 0; minG = 99.0f; }
        break;
      case FALL_WAIT_IMPACT:
        if (g < minG) minG = g;
        if (g > peakG) peakG = g;
        if (g >= IMPACT_G) { phase = FALL_SETTLE; t0 = now; }
        else if (now - t0 > IMPACT_WINDOW_MS) reset();   // alarme falso: sem impacto
        break;
      case FALL_SETTLE:
        if (g > peakG) peakG = g;
        if (now - t0 >= SETTLE_MS) {
          phase = FALL_WAIT_STILL; t0 = now;
          stillMin = 99.0f; stillMax = 0.0f; stillSum = 0; stillN = 0;
        }
        break;
      case FALL_WAIT_STILL:
        if (g < stillMin) stillMin = g;
        if (g > stillMax) stillMax = g;
        stillSum += g; stillN++;
        if (now - t0 >= STILL_WINDOW_MS) {
          float mean = stillN ? (float)(stillSum / stillN) : 0.0f;
          bool still = (stillMax - stillMin) < STILL_RANGE_G && fabsf(mean - 1.0f) < STILL_MEAN_TOL_G;
          evMinG = minG; evPeakG = peakG;
          reset();
          return still;
        }
        break;
    }
    return false;
  }
};
static FallDetector fall;

// ---- Botao / LED / motor --------------------------------------------
static unsigned long lastDebounceTime = 0;
static int lastButtonState = HIGH;

static void cancelFall() {
  fall.reset();
  activeFallAlert = false;
  digitalWrite(LED_PIN, LOW);
  if (MOTOR_PIN >= 0) digitalWrite(MOTOR_PIN, LOW);
  LOCK();
  shared.activeFallAlert = false;
  shared.fallInWindow = false;
  UNLOCK();
#if ENABLE_NETWORK
  xQueueReset(alertQueue);
  const uint8_t pending = 1;
  xQueueOverwrite(cancelQueue, &pending);
#endif
  Serial.println("Fall cancellation queued.");
}

static void checkButtonPress(unsigned long now) {
  int reading = digitalRead(BUTTON_PIN);
  if (reading != lastButtonState) lastDebounceTime = now;
  if ((now - lastDebounceTime) > DEBOUNCE_DELAY) {
    if (reading == LOW && (activeFallAlert || fall.phase != FALL_IDLE)) cancelFall();
  }
  lastButtonState = reading;
}

// Pre-queda: motor ligado enquanto espera o impacto. Queda confirmada: pulsa ate o botao.
static void motorStep(unsigned long now) {
  if (MOTOR_PIN < 0) return;
  bool on = false;
  if (fall.preFall()) on = true;
  else if (activeFallAlert) on = ((now / 400) % 2) == 0;
  digitalWrite(MOTOR_PIN, on ? HIGH : LOW);
}

static void onFallConfirmed() {
  activeFallAlert = true;
  digitalWrite(LED_PIN, HIGH);
  LOCK();
  shared.activeFallAlert = true;
  shared.fallInWindow = true;
  UNLOCK();
#if ENABLE_NETWORK
  AlertMessage m{fall.evMinG, fall.evPeakG, (uint32_t)millis()};
  xQueueOverwrite(alertQueue, &m);   // sai na hora, sem esperar a telemetria de 1 s
#endif
  Serial.printf("[FALL] confirmada: min_g=%.2f pico=%.2f\n", fall.evMinG, fall.evPeakG);
}

static void mpuStep(unsigned long now) {
  if (now - lastMpuReadTime < MPU_READ_INTERVAL) return;
  lastMpuReadTime += MPU_READ_INTERVAL;                      // sem drift acumulado
  if (now - lastMpuReadTime > 5 * MPU_READ_INTERVAL) lastMpuReadTime = now;   // resync

  if (!mpuOk) {
    if (now - lastMpuInitAttempt < 1000) return;
    lastMpuInitAttempt = now;
    mpuOk = initMPU6050();
    publishStatusFlags();
    if (mpuOk) Serial.printf("[MPU] pronto em 0x%02X.\n", mpu6050Address);
    else return;
  }

  MpuSample s;
  float rawAx;
  if (!readSingleMPUSample(s, rawAx)) {
    mpuOk = false;
    fall.reset();
    publishStatusFlags();
    return;
  }

  if (fall.update(s.g_force, now)) onFallConfirmed();

  LOCK();
  if (shared.n < BATCH_SIZE) shared.batch[shared.n++] = s;
  shared.xFault = xFault;
  shared.sumAx += rawAx; shared.sumAy += s.ay; shared.sumAz += s.az; shared.sumG += s.g_force;
  shared.mpuN++;
  UNLOCK();
}
#endif  // ENABLE_MPU6050

// =====================================================================
//  Task de sensores (dona exclusiva do barramento I2C depois do boot)
// =====================================================================
static void sensorTask(void *) {
  startI2C();
  Serial.printf("[I2C] SDA=%d (%s) SCL=%d (%s) clk=%lu Hz\n",
                I2C_SDA_PIN, digitalRead(I2C_SDA_PIN) ? "HIGH" : "LOW",
                I2C_SCL_PIN, digitalRead(I2C_SCL_PIN) ? "HIGH" : "LOW",
                static_cast<unsigned long>(I2C_CLOCK_HZ));
  scanI2CBus();

  maxOk = initMax30102();
#if ENABLE_MPU6050
  mpuOk = initMPU6050();
  Serial.println(mpuOk ? "[MPU] pronto." : "[MPU] indisponivel; publicando sem aceleracao (nova tentativa a cada 1 s).");
  lastMpuReadTime = millis();
#endif
  publishStatusFlags();

  TickType_t lastWake = xTaskGetTickCount();
  for (;;) {
    unsigned long now = millis();

    if (maxOk) {
      if (!processMax30102(now)) { maxOk = false; publishStatusFlags(); }
    } else {
      maxRecoveryStep(now);
    }

#if ENABLE_MPU6050
    checkButtonPress(now);
    mpuStep(now);
    motorStep(now);
#endif

    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(5));
  }
}

// =====================================================================
//  Rede
// =====================================================================
#if ENABLE_NETWORK
bool appendPayload(char *payload, size_t capacity, size_t &offset, const char *format, ...) {
  if (offset >= capacity) return false;
  va_list args;
  va_start(args, format);
  int written = vsnprintf(payload + offset, capacity - offset, format, args);
  va_end(args);
  if (written < 0 || static_cast<size_t>(written) >= capacity - offset) return false;
  offset += static_cast<size_t>(written);
  return true;
}

void publishBatchPayload(const Shared &s, float minGInBatch) {
  static TelemetryMessage message;
  char *payload = message.payload;
  const bool fingerDetected = s.maxOk && s.ir >= FINGER_IR_THRESHOLD;

  char tempStr[16];
  if (validTempRead) snprintf(tempStr, sizeof(tempStr), "%.1f", currentTempC);
  else snprintf(tempStr, sizeof(tempStr), "null");

  size_t offset = 0;
  bool complete = appendPayload(payload, PAYLOAD_SIZE, offset,
    "{"
    "\"ir\":%ld,\"red\":%ld,\"bpm\":%.1f,\"avg_bpm\":%d,\"finger_detected\":%s,"
    "\"temperature_c\":%s,\"temperature_valid\":%s,"
    "\"mpu_valid\":%s,\"max_valid\":%s,\"fall_verdict\":\"%s\",\"min_g_dip\":%.2f,"
    "\"fall_canceled\":false,\"accel_batch\":[",
    s.ir, s.red, s.bpm, s.avgBpm,
    fingerDetected ? "true" : "false",
    tempStr, validTempRead ? "true" : "false",
    (ENABLE_MPU6050 && s.mpuOk) ? "true" : "false",
    s.maxOk ? "true" : "false",
    s.fallInWindow ? "fall" : "no fall",
    minGInBatch);

  for (int i = 0; complete && i < s.n; i++) {
    complete = appendPayload(payload, PAYLOAD_SIZE, offset, "[%.2f,%.2f,%.2f,%.2f]%s",
                             s.batch[i].ax, s.batch[i].ay, s.batch[i].az, s.batch[i].g_force,
                             (i < s.n - 1) ? "," : "");
  }
  complete = complete && appendPayload(payload, PAYLOAD_SIZE, offset, "]}");
  if (!complete) {
    Serial.println("Telemetry serialization failed: payload too large.");
    return;
  }
  xQueueOverwrite(telemetryQueue, &message);
}

void networkTask(void *) {
  static TelemetryMessage outgoing;
  WiFi.mode(WIFI_STA);
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setSocketTimeout(2);
  if (!mqttClient.setBufferSize(PAYLOAD_SIZE + 128)) {
    Serial.println("Cannot allocate MQTT buffer.");
    vTaskDelete(nullptr);
    return;
  }
  for (;;) {
    netWifiOk = (WiFi.status() == WL_CONNECTED);
    if (!netWifiOk) {
      unsigned long now = millis();
      if (lastWifiConnectionAttempt == 0 || now - lastWifiConnectionAttempt >= WIFI_RECONNECT_INTERVAL) {
        lastWifiConnectionAttempt = now;
        Serial.println("[NET] Wi-Fi: tentando conectar...");
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      }
    } else {
      netMqttOk = mqttClient.connected();
      if (!netMqttOk) {
        unsigned long now = millis();
        if (lastMqttConnectionAttempt == 0 || now - lastMqttConnectionAttempt >= MQTT_RECONNECT_INTERVAL) {
          lastMqttConnectionAttempt = now;
          char clientId[32];
          snprintf(clientId, sizeof(clientId), "wearable-%012llX",
                   static_cast<unsigned long long>(ESP.getEfuseMac() & 0xFFFFFFFFFFFFULL));
          Serial.printf("[NET] MQTT conectando a %s:%u (IP local %s)\n", MQTT_BROKER,
                        static_cast<unsigned int>(MQTT_PORT), WiFi.localIP().toString().c_str());
          if (mqttClient.connect(clientId, MQTT_USERNAME, MQTT_PASSWORD)) {
            Serial.println("[NET] MQTT conectado.");
          } else {
            netMqttState = mqttClient.state();
            Serial.printf("[NET] MQTT falhou: state=%d (-2 broker inalcancavel, -4 timeout, 4/5 credenciais)\n", netMqttState);
          }
        }
      } else {
        mqttClient.loop();
        uint8_t pending;
        AlertMessage alert;
        if (xQueuePeek(cancelQueue, &pending, 0) == pdTRUE) {
          // 1) cancelamento tem prioridade
          if (mqttClient.publish(MQTT_TOPIC, "{\"fall_canceled\":true}")) {
            xQueueReceive(cancelQueue, &pending, 0);
            xQueueReset(alertQueue);
            xQueueReset(telemetryQueue);   // descarta medicao anterior ao cancelamento
            Serial.println("[NET] cancelamento enviado.");
          } else {
            Serial.println("[NET] cancelamento falhou; tentando de novo.");
          }
        } else if (xQueuePeek(alertQueue, &alert, 0) == pdTRUE) {
          // 2) alerta de queda imediato
          char buf[192];
          snprintf(buf, sizeof(buf),
                   "{\"fall_verdict\":\"fall\",\"fall_canceled\":false,\"min_g_dip\":%.2f,\"peak_g\":%.2f,\"uptime_ms\":%lu}",
                   alert.minG, alert.peakG, static_cast<unsigned long>(alert.uptimeMs));
          if (mqttClient.publish(MQTT_TOPIC, buf)) {
            xQueueReceive(alertQueue, &alert, 0);
            netPublishOk++;
            Serial.println("[NET] alerta de queda enviado.");
          } else {
            netPublishFail++; netMqttState = mqttClient.state();
          }
        } else if (xQueueReceive(telemetryQueue, &outgoing, 0) == pdTRUE) {
          // 3) telemetria periodica
          if (mqttClient.publish(MQTT_TOPIC, outgoing.payload)) netPublishOk++;
          else { netPublishFail++; netMqttState = mqttClient.state(); }
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}
#endif  // ENABLE_NETWORK

// =====================================================================
//  Relatorio serial (1 Hz)
// =====================================================================
void printReport(const Shared &s) {
  const char *finger = "SEM DEDO";
  if (s.ir >= ADC18_SATURATION - 100) finger = "SATURADO";
  else if (s.ir >= FINGER_IR_THRESHOLD) finger = "DEDO OK";

  if (!s.maxOk) {
    Serial.println("[MAX] indisponivel (aguardando reinicializacao)");
  } else {
    Serial.printf("[MAX] %s | IR=%ld (min %ld / max %ld) RED=%ld | %lu amostras/s (esperado ~100) | BPM=%.1f media=%d | limiar=%ld\n",
                  finger, s.ir, s.maxSamples ? s.irMin : 0L, s.irMax, s.red,
                  static_cast<unsigned long>(s.maxSamples), s.bpm, s.avgBpm, FINGER_IR_THRESHOLD);
  }

#if ENABLE_NTC
  if (validTempRead)
    Serial.printf("[NTC] %.0f mV | R=%.0f ohm | T=%.2f C\n", lastNtcMv, lastNtcOhm, currentTempC);
  else
    Serial.printf("[NTC] leitura INVALIDA (%.0f mV; valido: 100..3050 mV)\n", lastNtcMv);
#endif

#if ENABLE_MPU6050
  if (s.mpuOk && s.mpuN) {
    float n = (float)s.mpuN;
    Serial.printf("[MPU] medias 1 s: ax=%.3f ay=%.3f az=%.3f | g=%.3f | %lu amostras (esperado ~50)%s\n",
                  s.sumAx / n, s.sumAy / n, s.sumAz / n, s.sumG / n,
                  static_cast<unsigned long>(s.mpuN),
                  s.xFault ? " | EIXO X EM FALHA" : "");
    if (fabsf(s.sumG / n - 1.0f) > 0.25f)
      Serial.println("[MPU] AVISO: |g| medio em repouso longe de 1 g -> verifique montagem/calibracao.");
  } else {
    Serial.println("[MPU] indisponivel");
  }
#endif

#if ENABLE_NETWORK
  Serial.printf("[NET] wifi=%s mqtt=%s publicados=%lu falhas=%lu ultimo_state=%d\n",
                netWifiOk ? "OK" : "OFF", netMqttOk ? "OK" : "OFF",
                static_cast<unsigned long>(netPublishOk),
                static_cast<unsigned long>(netPublishFail), static_cast<int>(netMqttState));
#endif
}

// =====================================================================
//  setup / loop
// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println();
  Serial.printf("=== Wearable v4 | MPU=%d NET=%d NTC=%d | 3,3 V ===\n",
                ENABLE_MPU6050, ENABLE_NETWORK, ENABLE_NTC);

  analogReadResolution(12);

#if ENABLE_MPU6050
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  if (MOTOR_PIN >= 0) { pinMode(MOTOR_PIN, OUTPUT); digitalWrite(MOTOR_PIN, LOW); }
#endif

  dataMutex = xSemaphoreCreateMutex();
  if (!dataMutex) { Serial.println("Cannot create mutex."); while (true) delay(1000); }

#if ENABLE_NETWORK
  telemetryQueue = xQueueCreate(1, sizeof(TelemetryMessage));
  alertQueue     = xQueueCreate(1, sizeof(AlertMessage));
  cancelQueue    = xQueueCreate(1, sizeof(uint8_t));
  if (!telemetryQueue || !alertQueue || !cancelQueue ||
      xTaskCreatePinnedToCore(networkTask, "mqtt", 6144, nullptr, 1, nullptr, 0) != pdPASS) {
    Serial.println("Cannot start MQTT task; check available memory.");
    while (true) delay(1000);
  }
#endif

  // Sensores no core 1 com prioridade acima do loop(); Wi-Fi/MQTT ficam no core 0.
  if (xTaskCreatePinnedToCore(sensorTask, "sensors", 8192, nullptr, 2, nullptr, 1) != pdPASS) {
    Serial.println("Cannot start sensor task; check available memory.");
    while (true) delay(1000);
  }
}

void loop() {
  static unsigned long lastReportTime = 0;
  static Shared snap;
  unsigned long now = millis();

  if (now - lastReportTime >= REPORT_INTERVAL) {
    lastReportTime = now;

    takeSnapshot(snap);
    float minG = snap.n ? snap.batch[0].g_force : 1.0f;
    for (int i = 1; i < snap.n; i++) minG = min(minG, snap.batch[i].g_force);

    readNtcTemperature();     // fora da task I2C: nao atrasa os sensores
    printReport(snap);
#if ENABLE_NETWORK
    publishBatchPayload(snap, minG);
#endif
  }
  delay(10);
}