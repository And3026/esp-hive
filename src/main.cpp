#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLEScan.h>
#include <BLEAdvertising.h>
#include <BLEAdvertisedDevice.h>
#include <BLE2902.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <HX711.h>
#include <Preferences.h>
#include <esp_sleep.h>

#include "ble_protocol.h"

using namespace BleProtocol;

// Назначение выводов платы ESP32-C3
#define PIN_HX_DT       3 // Данные АЦП HX711
#define PIN_HX_SCK      4 // Тактирование АЦП HX711
#define PIN_ONEWIRE     5 // Линия данных датчиков DS18B20 (рамок)
#define PIN_VBAT_ADC    0 // Измерение напряжения батареи через делитель
#define PIN_WAKE_BTN    1 // Кнопка/геркон калибровки (пробуждение)

// UUID BLE сервиса настройки весов
#define SERVICE_UUID        "0000fff0-0000-1000-8000-00805f9b34fb"
#define CHAR_WEIGHT_UUID    "0000fff1-0000-1000-8000-00805f9b34fb"
#define CHAR_CMD_UUID       "0000fff2-0000-1000-8000-00805f9b34fb"

HX711 scale;
OneWire oneWire(PIN_ONEWIRE);
DallasTemperature tempSensors(&oneWire);
Preferences prefs;

// Данные в RTC-памяти (сохраняются в глубоком сне)
RTC_DATA_ATTR float    scale_factor     = 21.45f;
RTC_DATA_ATTR long     scale_offset     = 0;
RTC_DATA_ATTR uint16_t my_network_id    = 0xBEEF;
RTC_DATA_ATTR bool     is_synced        = false; // true = фаза сна согласована с базой
RTC_DATA_ATTR uint8_t  missed_sync_cnt  = 0;     // Счетчик пропущенных сеансов
RTC_DATA_ATTR uint16_t assignedSleepSec = 45;    // По умолчанию 45 сек (режим быстрого поиска)

uint16_t myMacTail      = 0;
bool     syncReceived   = false;
bool     phoneConnected = false;
BLECharacteristic* pWeightChar = nullptr;

// Коллбэки BLE-сервера сателлита
class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) override { phoneConnected = true; }
  void onDisconnect(BLEServer* pServer) override { phoneConnected = false; }
};

// Прием команд калибровки от смартфона
class CalibCmdCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pChar) override {
    std::string rxVal = pChar->getValue();
    if (rxVal.empty()) return;
    uint8_t cmd = rxVal[0];

    // Команда: Сброс нуля (Тара)
    if (cmd == 0x01) {
      scale.tare(15);
      scale_offset = scale.get_offset();
      prefs.begin("scale_cfg", false);
      prefs.putLong("offset", scale_offset);
      prefs.end();
    } 
    // Команда: Калибровка эталоном
    else if (cmd == 0x02 && rxVal.length() >= 5) {
      float knownWeight = 0.0f;
      memcpy(&knownWeight, &rxVal[1], sizeof(float));
      if (knownWeight > 0.05f) {
        scale.set_scale(1.0f);
        scale.set_offset(scale_offset);
        float rawVal = scale.get_value(15);
        scale_factor = rawVal / knownWeight;
        scale.set_scale(scale_factor);
        prefs.begin("scale_cfg", false);
        prefs.putFloat("factor", scale_factor);
        prefs.end();
      }
    } 
    // Команда: Немедленный уход в сон
    else if (cmd == 0x00) {
      scale.power_down();
      BLEDevice::deinit(false);
      esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_WAKE_BTN, ESP_GPIO_WAKEUP_GPIO_LOW);
      esp_sleep_enable_timer_wakeup((uint64_t)assignedSleepSec * 1000000ULL);
      esp_deep_sleep_start();
    }
  }
};

// Интерактивный режим калибровки весов при удержании кнопки/геркона
void runCalibrationMode() {
  scale.begin(PIN_HX_DT, PIN_HX_SCK);
  scale.set_scale(scale_factor);
  scale.set_offset(scale_offset);

  BLEDevice::init("HIVE-SCALE-SETUP");
  BLEServer* pServer = BLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());

  BLEService* pService = pServer->createService(SERVICE_UUID);
  pWeightChar = pService->createCharacteristic(CHAR_WEIGHT_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  pWeightChar->addDescriptor(new BLE2902());

  BLECharacteristic* pCmdChar = pService->createCharacteristic(CHAR_CMD_UUID, BLECharacteristic::PROPERTY_WRITE);
  pCmdChar->setCallbacks(new CalibCmdCallbacks());
  pService->start();

  BLEAdvertising* pAdv = BLEDevice::getAdvertising();
  pAdv->addServiceUUID(SERVICE_UUID);
  pAdv->setScanResponse(true);
  pAdv->start();

  // Трансляция веса в реальном времени (до 3 минут ожидания)
  uint32_t sessionTimer = millis();
  while (millis() - sessionTimer < 180000) {
    if (scale.is_ready()) {
      float currentW = scale.get_units(2);
      if (phoneConnected) {
        pWeightChar->setValue((uint8_t*)&currentW, sizeof(float));
        pWeightChar->notify();
        sessionTimer = millis(); // Сбрасываем таймаут при активности
      }
    }
    delay(300);
  }

  // Завершение сеанса
  scale.power_down();
  BLEDevice::deinit(false);
  esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_WAKE_BTN, ESP_GPIO_WAKEUP_GPIO_LOW);
  esp_sleep_enable_timer_wakeup((uint64_t)assignedSleepSec * 1000000ULL);
  esp_deep_sleep_start();
}

// Прием квитанции SyncResponse от базовой станции
class SyncResponseCallback : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice advertisedDevice) override {
    if (!advertisedDevice.haveManufacturerData()) return;
    std::string mData = advertisedDevice.getManufacturerData();

    if (mData.length() == sizeof(SyncResponse)) {
      const SyncResponse* resp = (const SyncResponse*)mData.data();
      
      // Проверяем принадлежность своей пасеке и адрес
      if (resp->magic == MAGIC_BASE && resp->network_id == my_network_id && resp->targetMacTail == myMacTail) {
        assignedSleepSec = resp->nextSleepSec; // Фиксируем персональный интервал сна
        syncReceived     = true;

        // Исполнение дистанционных команд
        if (resp->command == CMD_TARE_SCALE) {
          scale.begin(PIN_HX_DT, PIN_HX_SCK);
          scale.set_scale(scale_factor);
          scale.tare(15);
          scale_offset = scale.get_offset();
          scale.power_down();
          prefs.begin("scale_cfg", false);
          prefs.putLong("offset", scale_offset);
          prefs.end();
        } else if (resp->command == CMD_CALIBRATE_SCALE) {
          float knownWeightKg = resp->arg_weight / 10.0f;
          if (knownWeightKg > 0.05f) {
            scale.begin(PIN_HX_DT, PIN_HX_SCK);
            scale.set_scale(1.0f);
            scale.set_offset(scale_offset);
            float rawDiff = scale.get_value(15);
            scale_factor  = rawDiff / knownWeightKg;
            scale.power_down();
            prefs.begin("scale_cfg", false);
            prefs.putFloat("factor", scale_factor);
            prefs.end();
          }
        }
      }
    }
  }
};

// Замер напряжения батареи
void readBattery(uint16_t& vbat_mv, uint8_t& vbat_pct) {
  uint32_t sumMv = 0;
  for (int i = 0; i < 8; i++) {
    sumMv += analogReadMilliVolts(PIN_VBAT_ADC);
    delay(2);
  }
  vbat_mv = (uint16_t)((sumMv / 8) * 2); // С учетом делителя 1:1
  if (vbat_mv <= 3000)      vbat_pct = 0;
  else if (vbat_mv >= 3350) vbat_pct = 100;
  else                      vbat_pct = (uint8_t)((vbat_mv - 3000) * 100 / 350);
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_WAKE_BTN, INPUT_PULLUP);

  // Получаем младшие 2 байта MAC-адреса чипа
  uint64_t fullMac = ESP.getEfuseMac();
  myMacTail = (uint16_t)(fullMac & 0xFFFF);

  // Считываем калибровочные коэффициенты
  prefs.begin("scale_cfg", true);
  scale_factor  = prefs.getFloat("factor", 21.45f);
  scale_offset  = prefs.getLong("offset", 0);
  my_network_id = prefs.getUShort("net_id", 0xBEEF);
  prefs.end();

  // Проверка пробуждения от кнопки калибровки
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO || digitalRead(PIN_WAKE_BTN) == LOW) {
    runCalibrationMode();
    return;
  }

  // 1. Опрос тензометрических датчиков HX711
  scale.begin(PIN_HX_DT, PIN_HX_SCK);
  scale.set_scale(scale_factor);
  scale.set_offset(scale_offset);

  int32_t weight_g = WEIGHT_ERROR;
  if (scale.wait_ready_timeout(250)) {
    float wKg = scale.get_units(5);
    weight_g  = (int32_t)(wKg * 1000.0f);
  }
  scale.power_down(); // Гасим HX711 для экономии питания

  // 2. Инициализация и опрос датчиков температуры DS18B20 по рамкам
  SensorPayload payload;
  payload.magic      = MAGIC_SENSOR;
  payload.network_id = my_network_id;
  payload.macTail    = myMacTail;
  payload.weight_g   = weight_g;

  tempSensors.begin();
  uint8_t detectedSensors = tempSensors.getDeviceCount();
  if (detectedSensors > MAX_FRAMES) detectedSensors = MAX_FRAMES;
  payload.temp_count = detectedSensors;

  for (int f = 0; f < MAX_FRAMES; f++) {
    payload.temps[f] = TEMP_ERROR;
  }

  if (detectedSensors > 0) {
    tempSensors.setWaitForConversion(true);
    tempSensors.requestTemperatures();
    for (uint8_t i = 0; i < detectedSensors; i++) {
      float tC = tempSensors.getTempCByIndex(i);
      if (tC > -55.0f && tC < 125.0f) {
        payload.temps[i] = (int16_t)(tC * 10.0f);
      }
    }
  }

  // 3. Замер уровня заряда батареи
  uint16_t vbat_mv = 0;
  uint8_t  vbat_pct = 0;
  readBattery(vbat_mv, vbat_pct);
  payload.vbat_mv  = vbat_mv;
  payload.vbat_pct = vbat_pct;

  // 4. Отправка пакета телеметрии в эфир
  BLEDevice::init("");
  BLEAdvertising* pAdv = BLEDevice::getAdvertising();
  BLEAdvertisementData advData;
  std::string pStr((char*)&payload, sizeof(payload));
  advData.setManufacturerData(pStr);
  pAdv->setAdvertisementData(advData);
  pAdv->start();
  delay(120); // Длительность излучения пакета
  pAdv->stop();

  // 5. Ожидание ответной квитанции сна от базы
  BLEScan* pScan = BLEDevice::getScan();
  SyncResponseCallback cb;
  pScan->setAdvertisedDeviceCallbacks(&cb);
  pScan->setActiveScan(true);
  pScan->setInterval(40);
  pScan->setWindow(38);
  pScan->start(1, false);

  uint32_t waitStart = millis();
  while (!syncReceived && (millis() - waitStart < 1000)) {
    delay(10);
  }
  pScan->stop();
  pScan->clearResults();
  BLEDevice::deinit(false);

  // 6. Логика двухрежимного сна: синхронизированный или режим поиска
  if (syncReceived) {
    is_synced = true;
    missed_sync_cnt = 0;
  } else {
    if (is_synced) {
      missed_sync_cnt++;
      // Если пропущено 3 сеанса подряд — сбрасываемся в быстрый поиск
      if (missed_sync_cnt >= 3) {
        is_synced = false;
        assignedSleepSec = 45 + (esp_random() % 10);
      } else {
        assignedSleepSec = 900; // Одиночный пропуск: спим дефолтные 15 минут
      }
    } else {
      // Узел еще не привязан к фазе базы — спим короткими интервалами 45..55 сек
      assignedSleepSec = 45 + (esp_random() % 10);
    }
  }

  // 7. Переход сателлита в Deep Sleep
  esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_WAKE_BTN, ESP_GPIO_WAKEUP_GPIO_LOW);
  esp_sleep_enable_timer_wakeup((uint64_t)assignedSleepSec * 1000000ULL);
  esp_deep_sleep_start();
}

void loop() {
  // Не используется
}