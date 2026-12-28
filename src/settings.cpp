#include "settings.h"

#include <Arduino.h>
#include <Preferences.h>

#include <string.h>

#include "config.h"
#include "state.h"

namespace {

// Единый экземпляр хранилища, открывается в settings::begin()
Preferences prefs;

// A5: mm и xy хранятся одним блобом "cmap" - запись NVS атомарна,
// обрыв питания между записями не оставит новую карту со старыми
// габаритами (раздельные блобы "mm"/"xy" прежнего формата могли)
struct MapBlob {
    MM mm;
    uint8_t xy[LED_MAX][2];
};
static_assert(sizeof(MapBlob) == sizeof(MM) + LED_MAX * 2,
              "MapBlob без паддинга");

// Проверка калибровочной карты: среди первых ledAm записей xy есть
// хотя бы одна ненулевая координата. Вызывается после загрузки из NVS:
// xy перед этим обнулен, ненулевые записи означают реально прочитанный
// блоб
bool calibMapValid() {
    for (uint16_t i = 0; i < cfg.ledAm && i < LED_MAX; i++) {
        if (xy[i][0] != 0 || xy[i][1] != 0) {
            return true;
        }
    }
    return false;
}

void reportWriteError(const char* what) {
    Serial.print("[settings] ошибка записи в NVS: ");
    Serial.println(what);
}

}  // namespace

// Владелец определения calibCount (extern в state.h): протяженность
// откалиброванной части карты. Присваивается в begin() и калибровочном
// finish (calib.cpp), читает effects::fillCalibTail
uint16_t calibCount = 0;

namespace settings {

void begin() {
    // Дефолты применяются ДО попытки открыть NVS (A4): при отказе
    // prefs.begin (битая/занятая NVS) устройство стартует с рабочими
    // значениями, а не темным ledAm=0. Сохранение при этом невозможно,
    // но гирлянда работает и эффекты рендерятся
    cfg.ledAm = DEFAULT_LED_AM;
    cfg.power = DEFAULT_POWER;
    cfg.bright = DEFAULT_BRIGHT;
    cfg.autoCh = DEFAULT_AUTO_CH;
    cfg.rndCh = DEFAULT_RND_CH;
    cfg.prdCh = DEFAULT_PRD_CH;
    cfg.turnOff = false;
    cfg.offTmr = DEFAULT_OFF_TMR;
    for (uint8_t i = 0; i < EFFECT_COUNT; i++) {
        effs[i].fav = DEFAULT_FAV;
        effs[i].scale = DEFAULT_SCALE;
        effs[i].speed = DEFAULT_SPEED;
    }
    // габариты по умолчанию (как у MM оригинала)
    mm.minY = 0;
    mm.maxY = 255;
    mm.minX = 0;
    mm.maxX = 255;
    mm.w = 255;
    mm.h = 255;
    memset(xy, 0, sizeof(xy));

    if (!prefs.begin(NVS_NAMESPACE, false)) {
        Serial.println("[settings] не удалось открыть NVS, настройки "
                       "сохраняться не будут");
        return;
    }

    // Версия схемы: при первом старте или несовпадении - дефолты оригинала
    const bool fresh = prefs.getUChar("ver", 0) != SCHEMA_VER;

    // --- общие настройки (Cfg оригинала): дефолты уже применены ---
    if (!fresh && prefs.isKey("cfg") &&
        prefs.getBytes("cfg", &cfg, sizeof(cfg)) == sizeof(cfg)) {
        // загружено
    } else {
        if (prefs.putBytes("cfg", &cfg, sizeof(cfg)) != sizeof(cfg)) {
            reportWriteError("cfg");
        }
    }
    // диапазоны на случай мусора в NVS
    if (cfg.ledAm < 1) cfg.ledAm = 1;
    if (cfg.ledAm > LED_MAX) cfg.ledAm = LED_MAX;
    if (cfg.prdCh < 1 || cfg.prdCh > PERIOD_MAX_MINUTES) {
        cfg.prdCh = DEFAULT_PRD_CH;
    }
    if (cfg.offTmr < 1 || cfg.offTmr > PERIOD_MAX_MINUTES) {
        cfg.offTmr = DEFAULT_OFF_TMR;
    }

    // --- настройки эффектов: дефолты уже применены ---
    if (!fresh && prefs.isKey("effs") &&
        prefs.getBytes("effs", effs, sizeof(effs)) == sizeof(effs)) {
        // загружено
    } else {
        if (prefs.putBytes("effs", effs, sizeof(effs)) != sizeof(effs)) {
            reportWriteError("effs");
        }
    }

    // --- калибровочная карта: mm и xy одним блобом "cmap" (A5) ---
    // Блоб не той длины - не карта: xy остается нулями, calibValid=false
    // (частичная перезапись мусором недопустима). Миграция со старого
    // формата: раздельные ключи "mm"/"xy" при первом чтении принимаются
    // как валидная карта и переносятся в "cmap" - существующая
    // калибровка переживает обновление прошивки; отсутствующий или
    // битый "mm" оставляет дефолтные габариты (как в старом коде),
    // старые ключи удаляются только после успешной записи
    bool migrated = false;
    if (prefs.isKey("cmap")) {
        MapBlob b;
        if (prefs.getBytesLength("cmap") == sizeof(b) &&
            prefs.getBytes("cmap", &b, sizeof(b)) == sizeof(b)) {
            mm = b.mm;
            memcpy(xy, b.xy, sizeof(xy));
            // A19/A1: окно миграции закрывается и здесь, но прежде чем
            // удалять старые ключи - сверяем их с cmap. Дубликаты
            // остатка переноса совпадают с cmap байт-в-байт - удаляем
            // (чистка A19). Отличающееся содержимое - сценарий отката:
            // владелец ушел на старую прошивку (она пишет раздельные
            // mm/xy), перекалибровал и вернулся на новую - свежая карта
            // лежит в старых ключах ПОЗЖЕ cmap, и прежний безусловный
            // remove молча терял ее, оставляя устройство со старой
            // картой. Такие ключи уводим в повторную миграцию общим
            // хвостом ниже, по правилам первой (атомарная запись cmap,
            // метка wasold по A24, удаление старых только после
            // успешной записи). Вырожденные ключи (mm отсутствует или
            // битый, xy не той длины) - мусор прежнего формата: просто
            // удаляем, cmap остается как была
            if (prefs.isKey("mm") || prefs.isKey("xy")) {
                // Чтение старого xy поверх глобала безопасно: длина
                // сверяется ДО чтения, блоб не того размера в глобал
                // не попадает; копия cmap остается в b.xy для отката
                // при вырожденном mm
                const bool xyOk =
                    prefs.isKey("xy") &&
                    prefs.getBytesLength("xy") == sizeof(xy) &&
                    prefs.getBytes("xy", xy, sizeof(xy)) == sizeof(xy);
                MM oldMm;
                const bool mmOk =
                    prefs.isKey("mm") &&
                    prefs.getBytes("mm", &oldMm, sizeof(oldMm)) == sizeof(oldMm);
                if (xyOk && mmOk &&
                    (memcmp(&oldMm, &b.mm, sizeof(MM)) != 0 ||
                     memcmp(xy, b.xy, sizeof(xy)) != 0)) {
                    // Старые ключи отличаются от cmap: это свежая карта
                    // отката. xy уже в глобале, габариты берем из старого
                    // mm; общий хвост ниже сделает saveMap + wasold
                    mm = oldMm;
                    migrated = true;
                    Serial.println("[settings] старые ключи карты "
                                   "отличаются от cmap (откат с "
                                   "перекалибровкой), переношу их "
                                   "повторной миграцией");
                } else {
                    // Дубликаты остатка переноса или вырожденные ключи:
                    // прежние правила ветки, cmap остается. При
                    // вырожденном mm глобал xy затерт чтением старого
                    // блоба - откат к cmap
                    if (xyOk && !mmOk) {
                        memcpy(xy, b.xy, sizeof(xy));
                    }
                    if (prefs.isKey("xy")) {
                        prefs.remove("xy");
                    }
                    if (prefs.isKey("mm")) {
                        prefs.remove("mm");
                    }
                }
            }
        } else {
            // A21: битый блоб удаляем - на следующем старте миграционная
            // ветка (нет "cmap" + есть "xy") снова достижима и карта
            // восстановится из старых ключей; если старых ключей нет -
            // следующий старт честно даст fallback. Это корректно
            prefs.remove("cmap");
            Serial.println("[settings] блоб cmap не той длины, карта "
                           "сброшена, битый блоб удален");
        }
    } else if (prefs.isKey("xy")) {
        if (prefs.getBytesLength("xy") == sizeof(xy) &&
            prefs.getBytes("xy", xy, sizeof(xy)) == sizeof(xy)) {
            // габариты: блоб "mm" не той длины или отсутствует - остаются
            // дефолты (как в старом коде)
            if (prefs.isKey("mm") &&
                prefs.getBytes("mm", &mm, sizeof(mm)) == sizeof(mm)) {
                // загружено
            }
            migrated = true;
        } else {
            Serial.println("[settings] блоб xy не той длины, карта "
                           "сброшена");
        }
    }
    if (migrated) {
        if (saveMap()) {
            // A24: метка "устройство работало на старой базе" - авточистка
            // старых retained-топиков выполняется только у мигрантов.
            // Пишется ДО удаления старых ключей: обрыв питания между
            // записью метки и удалением просто повторит миграцию с уже
            // стоящей меткой. Отказ записи метки не блокирует миграцию:
            // чистка в этом edge не состоится (старые retained останутся)
            if (prefs.putUChar("wasold", 1) != 1) {
                reportWriteError("wasold");
            }
            prefs.remove("mm");
            prefs.remove("xy");
            Serial.println("[settings] карта перенесена в блоб cmap");
        } else {
            Serial.println("[settings] перенос карты не удался, "
                           "повторится при следующем старте");
        }
    }
    calibValid = calibMapValid();
    // A16: протяженность откалиброванной части - ОДИН раз по НЕТРОНУТОЙ
    // карте из NVS (begin идет до effects::begin, хвост еще не
    // достроен). Сканируем все LED_MAX записей, не только [0..ledAm):
    // реальные записи за пределами текущего числа диодов не должны
    // накрываться синтетикой при повторном росте. Нулевая/пустая карта -
    // calibCount = 0
    calibCount = 0;
    for (uint16_t i = 0; i < LED_MAX; i++) {
        if (xy[i][0] != 0 || xy[i][1] != 0) {
            calibCount = i + 1;
        }
    }

    if (fresh) {
        if (prefs.putUChar("ver", SCHEMA_VER) != 1) {
            reportWriteError("ver");
        }
        Serial.println("[settings] первый старт или смена схемы, "
                       "записаны дефолты");
    }
}

void saveCfg() {
    if (prefs.putBytes("cfg", &cfg, sizeof(cfg)) != sizeof(cfg)) {
        reportWriteError("cfg");
    }
}

void saveEffs() {
    if (prefs.putBytes("effs", effs, sizeof(effs)) != sizeof(effs)) {
        reportWriteError("effs");
    }
}

bool saveMap() {
    MapBlob b;
    b.mm = mm;
    memcpy(b.xy, xy, sizeof(b.xy));
    if (prefs.putBytes("cmap", &b, sizeof(b)) != sizeof(b)) {
        reportWriteError("cmap");
        return false;
    }
    return true;
}

// A24: метка "работало на старой базе" - ставится в миграционной ветке
// begin() при переносе карты со старых ключей; читает mqtt.cpp (кэш в
// Mqtt::begin) для условия авточистки
bool oldBaseSeen() {
    return prefs.getUChar("wasold", 0) != 0;
}

// A18: разовая зачистка retained-топиков базовой прошивки (база MQTT_BASE
// без суффикса MAC, публикует mqtt.cpp при первом коннекте). Флаг в NVS
// ставится только после успешной публикации всех старых топиков - при
// отказе посреди чистка повторится на следующем коннекте
bool oldTopicsCleaned() {
    return prefs.getUChar("oldclean", 0) != 0;
}

bool markOldTopicsCleaned() {
    if (prefs.putUChar("oldclean", 1) != 1) {
        reportWriteError("oldclean");
        return false;
    }
    return true;
}

bool loadCert(uint8_t* buf, size_t bufSize, size_t* len) {
    *len = 0;
    if (!prefs.isKey("tlsder")) {
        return false;
    }
    // nvs_get_blob не читает блоб длиннее буфера: сверяем заранее
    const size_t total = prefs.getBytesLength("tlsder");
    if (total == 0 || total > bufSize) {
        return false;
    }
    const size_t n = prefs.getBytes("tlsder", buf, bufSize);
    if (n != total) {
        return false;
    }
    *len = n;
    return true;
}

bool saveCert(const uint8_t* buf, size_t len) {
    if (prefs.putBytes("tlsder", buf, len) != len) {
        reportWriteError("tlsder");
        return false;
    }
    return true;
}

bool loadKey(uint8_t* buf, size_t bufSize, size_t* len) {
    *len = 0;
    if (!prefs.isKey("tlskey")) {
        return false;
    }
    const size_t total = prefs.getBytesLength("tlskey");
    if (total == 0 || total > bufSize) {
        return false;
    }
    const size_t n = prefs.getBytes("tlskey", buf, bufSize);
    if (n != total) {
        return false;
    }
    *len = n;
    return true;
}

bool saveKey(const uint8_t* buf, size_t len) {
    if (prefs.putBytes("tlskey", buf, len) != len) {
        reportWriteError("tlskey");
        return false;
    }
    return true;
}

uint8_t certVersion() {
    return prefs.getUChar("tlsver", 0);
}

// Сброс метки версии ДО перезаписи блобов серта (calib.cpp): обрыв
// питания посреди записи не оставит метку актуальной версии со
// старыми блобами
bool resetCertVer() {
    if (prefs.putUChar("tlsver", 0) != 1) {
        reportWriteError("tlsver (сброс)");
        return false;
    }
    return true;
}

bool saveCertVer() {
    if (prefs.putUChar("tlsver", CERT_BLOB_VER) != 1) {
        reportWriteError("tlsver");
        return false;
    }
    return true;
}

bool loadWifi(char* ssidBuf, size_t ssidBufSize, char* passBuf, size_t passBufSize) {
    ssidBuf[0] = '\0';
    passBuf[0] = '\0';
    if (!prefs.isKey("ssid")) {
        return false;
    }
    prefs.getString("ssid", ssidBuf, ssidBufSize);
    prefs.getString("pass", passBuf, passBufSize);
    return ssidBuf[0] != '\0';
}

bool saveWifi(const char* ssid, const char* pass) {
    // putString возвращает длину записанной строки; для пустого пароля
    // (открытая сеть) успешная запись тоже возвращает 0 - как и отказ,
    // поэтому пустую запись проверяем фактическим прочтением (A20)
    bool ok = prefs.putString("ssid", ssid) == strlen(ssid);
    if (pass[0] != '\0') {
        ok = prefs.putString("pass", pass) == strlen(pass) && ok;
    } else {
        prefs.putString("pass", pass);
        if (!prefs.isKey("pass") || prefs.getString("pass", "") != "") {
            reportWriteError("wifi pass (пустая запись)");
            ok = false;
        }
    }
    if (!ok) {
        reportWriteError("wifi");
    }
    return ok;
}

void loadMqttHost(char* hostBuf, size_t hostBufSize) {
    // Буфер обнуляем явно: при записи длиннее буфера getString оставляет
    // его нетронутым, дефолт должен проставиться сам
    hostBuf[0] = '\0';
    if (prefs.isKey("mqtthost")) {
        prefs.getString("mqtthost", hostBuf, hostBufSize);
        return;
    }
    hostBuf[0] = '\0';  // пустой хост - MQTT выключен
}

void loadMqttPort(uint16_t* port) {
    *port = prefs.getUShort("mqttport", MQTT_PORT_DEFAULT);
}

void loadMqttUser(char* userBuf, size_t userBufSize) {
    userBuf[0] = '\0';
    if (prefs.isKey("mqttuser")) {
        prefs.getString("mqttuser", userBuf, userBufSize);
    }
}

void loadMqttPass(char* passBuf, size_t passBufSize) {
    passBuf[0] = '\0';
    if (prefs.isKey("mqttpass")) {
        prefs.getString("mqttpass", passBuf, passBufSize);
    }
}

bool saveMqttHost(const char* host) {
    // пустое имя (выключение MQTT): putString("") возвращает 0 и на
    // успех, и на отказ - проверяем фактическим прочтением (A20)
    if (host[0] != '\0') {
        if (prefs.putString("mqtthost", host) != strlen(host)) {
            reportWriteError("mqtthost");
            return false;
        }
    } else {
        prefs.putString("mqtthost", host);
        if (!prefs.isKey("mqtthost") ||
            prefs.getString("mqtthost", "") != "") {
            reportWriteError("mqtthost (пустая запись)");
            return false;
        }
    }
    return true;
}

bool saveMqttPort(uint16_t port) {
    if (prefs.putUShort("mqttport", port) != 1) {
        reportWriteError("mqttport");
        return false;
    }
    return true;
}

bool saveMqttUser(const char* user) {
    // пустой пользователь: фактическое прочтение вместо возврата
    // putString (A20)
    if (user[0] != '\0') {
        if (prefs.putString("mqttuser", user) != strlen(user)) {
            reportWriteError("mqttuser");
            return false;
        }
    } else {
        prefs.putString("mqttuser", user);
        if (!prefs.isKey("mqttuser") ||
            prefs.getString("mqttuser", "") != "") {
            reportWriteError("mqttuser (пустая запись)");
            return false;
        }
    }
    return true;
}

bool saveMqttPass(const char* pass) {
    // пустой пароль: фактическое прочтение вместо возврата putString (A20)
    if (pass[0] != '\0') {
        if (prefs.putString("mqttpass", pass) != strlen(pass)) {
            reportWriteError("mqttpass");
            return false;
        }
    } else {
        prefs.putString("mqttpass", pass);
        if (!prefs.isKey("mqttpass") ||
            prefs.getString("mqttpass", "") != "") {
            reportWriteError("mqttpass (пустая запись)");
            return false;
        }
    }
    return true;
}

}  // namespace settings
