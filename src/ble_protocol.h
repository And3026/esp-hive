#pragma once
#include <Arduino.h>

namespace BleProtocol {

// Магические числа для быстрой валидации заголовков пакетов
constexpr uint16_t MAGIC_SENSOR = 0xA55A; // Префикс телеметрии от сателлита
constexpr uint16_t MAGIC_BASE   = 0x5AA5; // Префикс квитанции от базовой станции

// Системные лимиты
constexpr uint8_t MAX_NODES  = 6; // Максимальное количество обслуживаемых ульев
constexpr uint8_t MAX_FRAMES = 4; // Максимальное количество термодатчиков на улей (рамок)

// Команды удаленного управления узлом (передаются в ответе базы)
enum Command : uint8_t {
    CMD_NONE            = 0x00, // Без команды (штатный опрос)
    CMD_TARE_SCALE      = 0x01, // Сброс нуля весов (тарирование)
    CMD_CALIBRATE_SCALE = 0x02, // Калибровка весов эталонным весом
    CMD_SET_NET_ID      = 0x03  // Смена сетевого идентификатора кластера
};

// Маркеры аппаратных и программных сбоев
constexpr int32_t WEIGHT_ERROR = -999999; // Ошибка чтения АЦП HX711
constexpr int16_t TEMP_ERROR   = -999;    // Ошибка шины 1-Wire DS18B20 (-99.9 °C)

// Пакет Сателлит -> База (ровно 22 байта, укладывается в 31 байт BLE Adv Manufacturer Data)
struct __attribute__((packed)) SensorPayload {
    uint16_t magic;                 // Сигнатура MAGIC_SENSOR (2 байта)
    uint16_t network_id;            // Идентификатор пасеки "свой-чужой" (2 байта)
    uint16_t macTail;               // Младшие 2 байта MAC-адреса передатчика (2 байта)
    int32_t  weight_g;              // Вес улья в граммах (4 байта)
    uint8_t  temp_count;            // Фактическое количество обнаруженных рамок (1 байт)
    int16_t  temps[MAX_FRAMES];     // Температуры рамок: T1, T2, T3, T4 (°C * 10) (8 байт)
    uint16_t vbat_mv;               // Напряжение аккумулятора в мВ (2 байта)
    uint8_t  vbat_pct;              // Оценочный остаток заряда АКБ в % (1 байт)
};

// Пакет База -> Сателлит (ровно 11 байт)
struct __attribute__((packed)) SyncResponse {
    uint16_t magic;                 // Сигнатура MAGIC_BASE (2 байта)
    uint16_t network_id;            // Идентификатор пасеки "свой-чужой" (2 байта)
    uint16_t targetMacTail;         // MAC-адрес целевого сателлита (2 байта)
    uint16_t nextSleepSec;          // Назначенный тайм-слот сна в секундах (2 байта)
    Command  command;               // Команда управления (1 байт)
    int16_t  arg_weight;            // Аргумент команды: эталонный вес * 10 (2 байта)
};

// Проверка размеров структур на этапе компиляции
static_assert(sizeof(SensorPayload) == 22, "SensorPayload size mismatch!");
static_assert(sizeof(SyncResponse) == 11,  "SyncResponse size mismatch!");

} // namespace BleProtocol