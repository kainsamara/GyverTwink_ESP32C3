#pragma once

#include <stddef.h>
#include <stdint.h>

// Настройки в энергонезависимой памяти (NVS, namespace из config.h).
// Дефолты - из config.h (повторяют оригинал 1.2). Ключ "ver" хранит версию
// схемы: при первом старте или несовпадении общие настройки и настройки
// эффектов сбрасываются к дефолтам; WiFi и MQTT-креды переживают смену
// схемы. Сохранение выполняется сразу при изменении (блобы маленькие).
namespace settings {

// Открыть NVS и загрузить все настройки в глобальное состояние
// (cfg, effs, mm, xy, calibValid). Вызывать один раз из setup.
void begin();

// Общие настройки (blob "cfg")
void saveCfg();

// Настройки эффектов (blob "effs", 22 x fav/scale/speed)
void saveEffs();

// Калибровочная карта и ее габариты (блоб "cmap": mm + xy одной записью
// NVS - обрыв питания не оставит новую карту со старыми габаритами).
// Запись вызывается калибровкой (этап B); при загрузке старые раздельные
// ключи "mm"/"xy" автоматически переносятся в "cmap".
bool saveMap();  // false при отказе записи

// A18/A24: разовая зачистка retained-топиков базовой прошивки (mqtt.cpp
// при первом успешном коннекте). false у mark - флаг не записан, чистка
// повторится на следующем коннекте. oldBaseSeen - "устройство
// мигрировало со старой карты" (метка ставится в миграционной ветке
// begin): чистка выполняется ТОЛЬКО у мигрантов, свежие устройства ее
// не запускают
bool oldBaseSeen();
bool oldTopicsCleaned();
bool markOldTopicsCleaned();

// Самоподписанный сертификат HTTPS-сервера калибровки (ECDSA P-256, DER).
// Генерируется на устройстве при первом старте, хранится в NVS.
// Ключ "tlsver" хранит версию блоба (CERT_BLOB_VER из config.h):
// при несовпадении серт перегенерируется. Порядок перезаписи
// (calib.cpp): сброс метки -> блобы -> метка, чтобы обрыв питания не
// оставил метку актуальной версии со старыми блобами.
bool loadCert(uint8_t* buf, size_t bufSize, size_t* len);
bool saveCert(const uint8_t* buf, size_t len);  // false при отказе записи
bool loadKey(uint8_t* buf, size_t bufSize, size_t* len);
bool saveKey(const uint8_t* buf, size_t len);   // false при отказе записи
uint8_t certVersion();   // фактическая версия блоба в NVS (0 - нет записи)
bool resetCertVer();     // сброс метки версии перед записью блобов
bool saveCertVer();      // метка после успешной записи обоих блобов

// Креды WiFi. saveWifi: false при отказе записи - вызывающий (net.cpp)
// показывает ошибку вместо молчаливого успеха с перезагрузкой в старые
// креды
bool loadWifi(char* ssidBuf, size_t ssidBufSize, char* passBuf, size_t passBufSize);
bool saveWifi(const char* ssid, const char* pass);

// Настройки MQTT-брокера. Хранятся здесь, применяет mqtt.cpp: при старте
// из begin и живом - при сохранении из веб-морды (applyBrokerSettings).
// Пустой хост - MQTT выключен. Возврат false - отказ записи NVS, морда
// показывает ошибку и не применяет настройки живьем.
void loadMqttHost(char* hostBuf, size_t hostBufSize);
void loadMqttPort(uint16_t* port);
void loadMqttUser(char* userBuf, size_t userBufSize);
void loadMqttPass(char* passBuf, size_t passBufSize);
bool saveMqttHost(const char* host);
bool saveMqttPort(uint16_t port);
bool saveMqttUser(const char* user);
bool saveMqttPass(const char* pass);

}  // namespace settings
