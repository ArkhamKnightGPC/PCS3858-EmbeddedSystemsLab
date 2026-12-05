#include <Arduino.h>
#include <Wire.h>

// Teste isolado do MAX30102 no ESP32 do projeto.
// Conexoes: SDA=GPIO21, SCL=GPIO22, GND comum. Serial: 115200 baud.
constexpr uint8_t MAX_ADDR = 0x57;
constexpr int SDA_PIN = 21;
constexpr int SCL_PIN = 22;
constexpr uint32_t I2C_HZ = 100000;

constexpr uint8_t REG_INT_STATUS_1 = 0x00;
constexpr uint8_t REG_FIFO_WRITE = 0x04;
constexpr uint8_t REG_FIFO_OVERFLOW = 0x05;
constexpr uint8_t REG_FIFO_READ = 0x06;
constexpr uint8_t REG_FIFO_DATA = 0x07;
constexpr uint8_t REG_FIFO_CONFIG = 0x08;
constexpr uint8_t REG_MODE_CONFIG = 0x09;
constexpr uint8_t REG_SPO2_CONFIG = 0x0A;
constexpr uint8_t REG_LED_RED = 0x0C;
constexpr uint8_t REG_LED_IR = 0x0D;
constexpr uint8_t REG_REVISION_ID = 0xFE;
constexpr uint8_t REG_PART_ID = 0xFF;

bool writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MAX_ADDR);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool readRegister(uint8_t reg, uint8_t &value) {
  Wire.beginTransmission(MAX_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(MAX_ADDR, static_cast<uint8_t>(1)) != 1) return false;
  value = Wire.read();
  return true;
}

bool readFifo(uint8_t *data, uint8_t length) {
  Wire.beginTransmission(MAX_ADDR);
  Wire.write(REG_FIFO_DATA);
  if (Wire.endTransmission(false) != 0) return false;
  uint8_t received = Wire.requestFrom(MAX_ADDR, length);
  if (received != length) {
    while (Wire.available()) Wire.read();
    return false;
  }
  for (uint8_t i = 0; i < length; ++i) data[i] = Wire.read();
  return true;
}

bool configureSensor() {
  // Reset, wait for reset completion, then configure red + IR at 100 samples/s.
  if (!writeRegister(REG_MODE_CONFIG, 0x40)) return false;
  delay(100);
  uint8_t mode = 0x40;
  for (uint8_t tries = 0; tries < 20 && (mode & 0x40); ++tries) {
    if (!readRegister(REG_MODE_CONFIG, mode)) return false;
    if (mode & 0x40) delay(10);
  }
  if (mode & 0x40) return false;

  const bool ok = writeRegister(REG_FIFO_WRITE, 0) &&
                  writeRegister(REG_FIFO_OVERFLOW, 0) &&
                  writeRegister(REG_FIFO_READ, 0) &&
                  writeRegister(REG_FIFO_CONFIG, 0x50) && // average 4, rollover
                  writeRegister(REG_MODE_CONFIG, 0x03) && // red + IR
                  writeRegister(REG_SPO2_CONFIG, 0x2F) && // 100 Hz, 411 us, 4096 nA
                  writeRegister(REG_LED_RED, 0x0A) &&
                  writeRegister(REG_LED_IR, 0x1F);
  uint8_t status;
  if (!ok || !readRegister(REG_INT_STATUS_1, status)) return false;

  uint8_t fifo, currentMode, spo2, red, ir;
  if (!readRegister(REG_FIFO_CONFIG, fifo) ||
      !readRegister(REG_MODE_CONFIG, currentMode) ||
      !readRegister(REG_SPO2_CONFIG, spo2) ||
      !readRegister(REG_LED_RED, red) || !readRegister(REG_LED_IR, ir)) return false;
  const bool valid = fifo == 0x50 && currentMode == 0x03 && spo2 == 0x2F &&
                     red == 0x0A && ir == 0x1F;
  Serial.printf("CONFIG %s fifo=0x%02X mode=0x%02X spo2=0x%02X red=0x%02X ir=0x%02X\n",
                valid ? "OK" : "FAIL", fifo, currentMode, spo2, red, ir);
  return valid;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Wire.begin(SDA_PIN, SCL_PIN, I2C_HZ);
  Wire.setTimeOut(50);

  uint8_t part = 0, revision = 0;
  if (!readRegister(REG_PART_ID, part) || !readRegister(REG_REVISION_ID, revision)) {
    Serial.println("ERRO: MAX30102 sem resposta I2C em 0x57; verifique alimentacao, GND, SDA e SCL.");
    return;
  }
  Serial.printf("MAX30102 standalone | SDA=%d SCL=%d I2C=%lu Hz | part=0x%02X revision=0x%02X\n",
                SDA_PIN, SCL_PIN, static_cast<unsigned long>(I2C_HZ), part, revision);
  if (part != 0x15) {
    Serial.println("ERRO: identificador de componente inesperado (esperado 0x15).");
    return;
  }
  if (!configureSensor()) {
    Serial.println("ERRO: configuracao do MAX30102 falhou; reinicie para tentar novamente.");
    return;
  }
  Serial.println("Leituras brutas: seq, vermelho, infravermelho (contagens ADC; nao sao BPM/SpO2).");
}

void loop() {
  static bool started = false;
  static uint32_t sequence = 0;
  static uint32_t lastError = 0;
  if (!started) {
    uint8_t part;
    started = readRegister(REG_PART_ID, part) && part == 0x15 && configureSensor();
    if (!started) {
      if (millis() - lastError >= 3000) {
        lastError = millis();
        Serial.println("Aguardando MAX30102; confira alimentacao e conexoes.");
      }
      delay(20);
      return;
    }
  }

  uint8_t writePtr, readPtr, overflow;
  if (!readRegister(REG_FIFO_WRITE, writePtr) ||
      !readRegister(REG_FIFO_READ, readPtr) ||
      !readRegister(REG_FIFO_OVERFLOW, overflow)) {
    Serial.println("ERRO: leitura dos ponteiros FIFO/I2C.");
    started = false;
    return;
  }
  if (overflow) {
    Serial.printf("AVISO: overflow FIFO=%u\n", overflow);
    writeRegister(REG_FIFO_OVERFLOW, 0);
  }
  uint8_t count = (writePtr - readPtr) & 0x1F;
  while (count) {
    const uint8_t batch = count > 5 ? 5 : count;
    uint8_t bytes[30];
    if (!readFifo(bytes, batch * 6)) {
      Serial.println("ERRO: leitura incompleta do FIFO/I2C.");
      started = false;
      return;
    }
    for (uint8_t i = 0; i < batch; ++i) {
      const uint8_t *b = &bytes[i * 6];
      const uint32_t red = ((uint32_t(b[0]) << 16) | (uint32_t(b[1]) << 8) | b[2]) & 0x3FFFF;
      const uint32_t ir = ((uint32_t(b[3]) << 16) | (uint32_t(b[4]) << 8) | b[5]) & 0x3FFFF;
      Serial.printf("%lu,%lu,%lu\n", static_cast<unsigned long>(++sequence),
                    static_cast<unsigned long>(red), static_cast<unsigned long>(ir));
    }
    count -= batch;
  }
  delay(2);
}
