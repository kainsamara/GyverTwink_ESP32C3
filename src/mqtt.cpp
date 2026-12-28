#include "mqtt.h"

#include <WiFi.h>
#include <esp_mac.h>
#include <string.h>

#include "config.h"
#include "calib.h"
#include "effects.h"
#include "net.h"
#include "settings.h"
#include "state.h"
#include "switcher.h"
#include "wifimgr.h"

// ----------------------------------------------------------------------------
// Таблица полей управления. Индексы идут в топики <base>/<имя>/set|state.
// next и prev - только команды (state-топиков нет, publishAll их не
// трогает). FIELD_PUB_COUNT - размер таблицы имен: служебного
// FIELD_REPUBLISH в ней НЕТ, все циклы по именам идут до FIELD_PUB_COUNT
// (раньше залетали на nullptr и рвали snprintf).
// ----------------------------------------------------------------------------

namespace {

enum Field : uint8_t {
    FIELD_POWER = 0,
    FIELD_BRIGHT,
    FIELD_EFFECT,
    FIELD_SCALE,
    FIELD_SPEED,
    FIELD_FAV,
    FIELD_AUTOCH,
    FIELD_RNDCH,
    FIELD_PERIOD,
    FIELD_TURNOFF,
    FIELD_OFFTIMER,
    FIELD_LEDAM,
    FIELD_NEXT,
    FIELD_PREV,
    FIELD_PUB_COUNT,  // 14 публичных полей: размер kFieldNames
    // служебное: перегнать текущее состояние (мусорная команда),
    // в таблице имен не участвует
    FIELD_REPUBLISH = FIELD_PUB_COUNT,
    FIELD_COUNT
};

const char* const kFieldNames[FIELD_PUB_COUNT] = {
    "power", "bright", "effect", "scale", "speed",
    "fav",   "autoch", "rndch",  "period", "turnoff",
    "offtimer", "ledam", "next", "prev",
};

// Options для select/effect: собирается один раз в begin
char s_optionsBuf[MQTT_OPTIONS_MAX];
// Статический буфер discovery: используется только из onConnect
// (контекст задачи библиотеки), гонок с loop нет
char s_discBuf[MQTT_DISCOVERY_MAX];

// Payload состояния поля (сырой текст). buf 32: имя эффекта до 25 символов.
bool fieldStatePayload(uint8_t field, char* buf, size_t size) {
    switch (field) {
        case FIELD_POWER: strlcpy(buf, cfg.power ? "ON" : "OFF", size); return true;
        case FIELD_BRIGHT: snprintf(buf, size, "%u", (unsigned)cfg.bright); return true;
        case FIELD_EFFECT: strlcpy(buf, EFF_NAMES[curEff], size); return true;
        case FIELD_SCALE: snprintf(buf, size, "%u", (unsigned)effs[curEff].scale); return true;
        case FIELD_SPEED: snprintf(buf, size, "%u", (unsigned)effs[curEff].speed); return true;
        case FIELD_FAV: strlcpy(buf, effs[curEff].fav ? "ON" : "OFF", size); return true;
        case FIELD_AUTOCH: strlcpy(buf, cfg.autoCh ? "ON" : "OFF", size); return true;
        case FIELD_RNDCH: strlcpy(buf, cfg.rndCh ? "ON" : "OFF", size); return true;
        case FIELD_PERIOD: snprintf(buf, size, "%u", (unsigned)cfg.prdCh); return true;
        case FIELD_TURNOFF: strlcpy(buf, cfg.turnOff ? "ON" : "OFF", size); return true;
        case FIELD_OFFTIMER: snprintf(buf, size, "%u", (unsigned)cfg.offTmr); return true;
        case FIELD_LEDAM: snprintf(buf, size, "%u", (unsigned)cfg.ledAm); return true;
        default: return false;
    }
}

// A18: имена старых discovery-топиков базовой прошивки (база MQTT_BASE
// без суффикса MAC). Пары компонент/поле повторяют kEntries
// publishDiscovery, но таблица своя: kEntries локальна и собрана под
// новую базу с суффиксом MAC
struct OldTopic {
    const char* comp;
    const char* field;
};
const OldTopic kOldDiscovery[] = {
    {"switch", "power"},    {"number", "bright"},  {"select", "effect"},
    {"number", "scale"},    {"number", "speed"},   {"switch", "fav"},
    {"button", "next"},     {"button", "prev"},    {"switch", "autoch"},
    {"switch", "rndch"},    {"number", "period"},  {"switch", "turnoff"},
    {"number", "offtimer"}, {"number", "ledam"},   {"sensor", "temp"},
};

// A22: кэш условий авточистки - читается один раз в Mqtt::begin (setup,
// loopTask); из колбека onConnect NVS не трогается вовсе.
// s_oldCleanPending ставит onConnect по факту успешной публикации,
// запись NVS делает update() в loopTask
static bool s_oldBaseSeen = false;  // метка "wasold" (мигрант со старой базы)
static bool s_oldCleanNeeded = false;  // мигрант, чистка еще не зафиксирована
static volatile bool s_oldCleanPending = false;  // публикации прошли

// A18/A24: разовая зачистка retained-топиков базовой прошивки. Пустой
// retained - стандартный способ заставить HA удалить сущность.
// Выполняется ТОЛЬКО у устройств, реально работавших на старой базе -
// мигрантов со старых ключей карты (метка "wasold" в миграционной ветке
// settings::begin); свежие устройства чистку не запускают вовсе. Отказ
// любой публикации посреди (брокер отвалился) - повтор на следующем
// коннекте: флаг NVS ставит loopTask только по факту успеха всех.
// Старая база MQTT_BASE короче новой с суффиксом - топики влезают в
// буфер MQTT_DISC_TOPIC_MAX с запасом
bool cleanupOldBaseTopics(espMqttClient* client) {
    if (!s_oldCleanNeeded) {
        return true;
    }
    char topic[MQTT_DISC_TOPIC_MAX];
    for (const auto& ot : kOldDiscovery) {
        snprintf(topic, sizeof(topic), "homeassistant/%s/%s/%s/config",
                 ot.comp, MQTT_BASE, ot.field);
        if (client->publish(topic, 1, true, "") == 0) {
            Serial.println("[mqtt] чистка старых топиков прервана, "
                           "повтор при следующем коннекте");
            return false;
        }
    }
    snprintf(topic, sizeof(topic), "%s/avail", MQTT_BASE);
    if (client->publish(topic, 1, true, "") == 0) {
        Serial.println("[mqtt] чистка старых топиков прервана, "
                       "повтор при следующем коннекте");
        return false;
    }
    // A23: старые state-топики - baseline публиковал состояние всех
    // полей таблицы кроме кнопок next/prev, плюс temp. Итого чистка:
    // 15 discovery + avail + 13 state = 29 публикаций
    for (uint8_t f = 0; f < FIELD_NEXT; ++f) {
        snprintf(topic, sizeof(topic), "%s/%s/state", MQTT_BASE,
                 kFieldNames[f]);
        if (client->publish(topic, 1, true, "") == 0) {
            Serial.println("[mqtt] чистка старых топиков прервана, "
                           "повтор при следующем коннекте");
            return false;
        }
    }
    snprintf(topic, sizeof(topic), "%s/temp/state", MQTT_BASE);
    if (client->publish(topic, 1, true, "") == 0) {
        Serial.println("[mqtt] чистка старых топиков прервана, "
                       "повтор при следующем коннекте");
        return false;
    }
    // A22: NVS из колбека не пишем - флаг запишет update() в loopTask
    s_oldCleanPending = true;
    Serial.println("[mqtt] старые retained-топики базовой прошивки "
                   "вычищены, фиксирую");
    return true;
}

}  // namespace

// ----------------------------------------------------------------------------
// Инициализация
// ----------------------------------------------------------------------------

void Mqtt::begin() {
    // A10: суффикс из трех младших байтов MAC - в clientId И в базу
    // топиков: у двух гирлянд на одном брокере раздельные дерево топиков
    // и uniq_id/dev.ids в HA discovery, команды не выполняются обеими.
    // clientIdBuf_ (char[24] из mqtt.h) вмещает <MQTT_BASE>-XXYYZZ;
    // espMqttClient хранит сырые указатели - буфер-член стабильный
    //
    // A1: MAC из eFuse (esp_read_mac), а не WiFi.macAddress(): в ядре
    // 3.3.13 WiFi.macAddress читает netif STA, которого может не быть -
    // на буте без сохраненной сети wifi::begin успевает открыть портал
    // (AP-only, STA-netif освобожден) раньше, чем сюда дойдет setup, и
    // вызов вернул бы нетронутый буфер: clientId, база топиков и
    // uniq_id HA собирались бы из мусора стека. Тот же корень, что
    // давал точку "GTwinkle-0000" (фикс раунда 1 в wifimgr.cpp).
    // Отказ чтения (теоретически невозможен, eFuse): деградация без
    // суффикса - база MQTT_BASE без хвоста, не мусор
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        Serial.println("[mqtt] MAC не прочитан");
        snprintf(clientIdBuf_, sizeof(clientIdBuf_), "%s", MQTT_BASE);
    } else {
        snprintf(clientIdBuf_, sizeof(clientIdBuf_), "%s-%02x%02x%02x",
                 MQTT_BASE, mac[3], mac[4], mac[5]);
    }

    // Топики строятся в стеке при использовании (loop и задача библиотеки
    // владеют раздельными стеками); стабильно живет только avail для LWT
    snprintf(willTopicBuf_, sizeof(willTopicBuf_), "%s/avail", clientIdBuf_);

    // A22/A24: условия авточистки старых retained-топиков читаются
    // здесь ОДИН раз (setup, loopTask): из колбека onConnect NVS не
    // трогаем. Чистка - только для устройств, мигрировавших со старой
    // базы (метка "wasold" из миграционной ветки settings::begin)
    s_oldBaseSeen = settings::oldBaseSeen();
    s_oldCleanNeeded = s_oldBaseSeen && !settings::oldTopicsCleaned();

    // Строка options для select/effect discovery (единожды, здесь же
    // контролируем переполнение)
    s_optionsBuf[0] = '\0';
    for (uint8_t i = 0; i < EFFECT_COUNT; ++i) {
        if (i > 0) {
            strlcat(s_optionsBuf, ",", sizeof(s_optionsBuf));
        }
        strlcat(s_optionsBuf, "\"", sizeof(s_optionsBuf));
        strlcat(s_optionsBuf, EFF_NAMES[i], sizeof(s_optionsBuf));
        strlcat(s_optionsBuf, "\"", sizeof(s_optionsBuf));
    }
    if (strlen(s_optionsBuf) >= sizeof(s_optionsBuf) - 1) {
        Serial.println("[mqtt] ВНИМАНИЕ: усечение буфера options");
    }

    // espMqttClient хранит СЫРЫЕ указатели: строки сеттеров обязаны жить
    // в стабильных буферах
    client_.setClientId(clientIdBuf_);
    // Last Will: недоступность видна HA сразу после потери устройства
    client_.setWill(willTopicBuf_, 1, true, "offline");

    client_.onConnect([this](bool sessionPresent) { onConnect(sessionPresent); });
    client_.onDisconnect([this](espMqttClientTypes::DisconnectReason reason) {
        onDisconnect(reason);
    });
    client_.onMessage(
        [this](const espMqttClientTypes::MessageProperties& properties,
               const char* topic, const uint8_t* payload, size_t len, size_t index,
               size_t total) {
            onMessage(properties, topic, payload, len, index, total);
        });

    // Настройки брокера из NVS (морда этапа A пишет их через POST /mqtt).
    // Порт 0 из NVS - дефолт 1883.
    char host[MQTT_HOST_LEN + 1];
    char user[MQTT_USER_LEN + 1];
    char pass[MQTT_PASS_LEN + 1];
    uint16_t port = 0;
    settings::loadMqttHost(host, sizeof(host));
    settings::loadMqttPort(&port);
    settings::loadMqttUser(user, sizeof(user));
    settings::loadMqttPass(pass, sizeof(pass));
    if (port == 0) {
        port = MQTT_PORT_DEFAULT;
    }

    // Первое подключение - сразу после появления STA; бэкофф удваивается
    // только по факту onDisconnect
    retryMs_ = MQTT_RETRY_MS;
    nextRetryMs_ = 0;
    brokerApply(host, port, user, pass);
    Serial.println("[mqtt] настроен");
}

// Заполнение стабильных буферов брокера и повторные setServer/setCredentials.
// Повторный вызов сеттеров допустим: они просто присваивают сырые указатели,
// данные копируются в CONNECT-пакет только при connect().
void Mqtt::brokerApply(const char* host, uint16_t port, const char* user,
                       const char* pass) {
    strlcpy(hostBuf_, host, sizeof(hostBuf_));
    brokerPort_ = port;
    strlcpy(userBuf_, user, sizeof(userBuf_));
    strlcpy(passBuf_, pass, sizeof(passBuf_));
    if (hostBuf_[0] == '\0') {
        // Пустой хост: MQTT неактивен, никаких подключений
        Serial.println("[mqtt] брокер не задан: MQTT неактивен");
        return;
    }
    client_.setServer(hostBuf_, brokerPort_);
    if (userBuf_[0] != '\0') {
        client_.setCredentials(userBuf_, passBuf_);
    } else {
        // Пустой пользователь: сбрасываем авторизацию, иначе в CONNECT-пакете
        // остался бы прежний логин
        client_.setCredentials(nullptr, nullptr);
    }
    // Немедленная попытка подключения с новыми настройками
    nextRetryMs_ = 0;
    Serial.print("[mqtt] брокер: ");
    Serial.print(hostBuf_);
    Serial.print(":");
    Serial.print(brokerPort_);
    if (userBuf_[0] == '\0') {
        Serial.print(" (без авторизации)");
    }
    Serial.println();
}

// Применение настроек брокера из веб-морды без перезагрузки.
void Mqtt::applyBrokerSettings(const char* host, uint16_t port, const char* user,
                               const char* pass) {
    if (client_.disconnected()) {
        // Сессии нет: применяем немедленно
        brokerApply(host, port, user, pass);
        return;
    }
    // Сессия живая или застряла в подключении: аккуратно останавливаем
    // (движок - внутренняя задача), применение - из update по факту
    // disconnected() или по дедлайну
    Serial.println("[mqtt] перезапуск сессии с новыми настройками");
    if (client_.connected()) {
        // HA сразу видит уход устройства, не дожидаясь срабатывания LWT
        if (client_.publish(willTopicBuf_, 1, true, "offline") == 0) {
            logPubFail("avail");
        }
        client_.disconnect();
    } else {
        // Застрявшую попытку подключения рвет сразу, MQTT-сессии еще нет
        client_.disconnect(true);
    }
    strlcpy(pendingHost_, host, sizeof(pendingHost_));
    pendingPort_ = port;
    strlcpy(pendingUser_, user, sizeof(pendingUser_));
    strlcpy(pendingPass_, pass, sizeof(pendingPass_));
    brokerRestartPending_ = true;
    brokerDeadlineMs_ = millis() + MQTT_BROKER_CLOSE_DEADLINE_MS;
}

const char* Mqtt::stateCode() const {
    if (hostBuf_[0] == '\0') {
        return "not_configured";
    }
    if (client_.connected()) {
        return "connected";
    }
    if (lastAttemptFailed_ && (int32_t)(millis() - nextRetryMs_) < 0) {
        return "error";
    }
    return "connecting";
}

// ----------------------------------------------------------------------------
// Основной цикл: применение очереди команд, реконнект, heartbeat
// ----------------------------------------------------------------------------

void Mqtt::update() {
    const uint32_t now = millis();

    // A22: фиксация авточистки в NVS - только из loopTask: колбек
    // onConnect (задача библиотеки) выставил pending по факту успешной
    // публикации всех старых топиков. При отказе записи кэш "нужна
    // чистка" остается - следующая сессия повторит публикации и запись,
    // идемпотентно и безвредно
    if (s_oldCleanPending) {
        s_oldCleanPending = false;
        if (settings::markOldTopicsCleaned()) {
            s_oldCleanNeeded = false;
            Serial.println("[mqtt] авточистка старой базы "
                           "зафиксирована");
        } else {
            Serial.println("[mqtt] флаг авточистки не записан, повтор "
                           "при следующем коннекте");
        }
    }

    // Перезапуск брокера (настройки из веб-морды): ждем закрытия сессии
    // с дедлайном, затем применяем новые setServer/setCredentials.
    // Прокачку делает внутренняя задача библиотеки, здесь только опрос.
    if (brokerRestartPending_) {
        if (client_.disconnected()) {
            brokerRestartPending_ = false;
            Serial.println("[mqtt] сессия закрыта, применяю новые настройки");
            brokerApply(pendingHost_, pendingPort_, pendingUser_, pendingPass_);
        } else if ((int32_t)(now - brokerDeadlineMs_) >= 0) {
            brokerRestartPending_ = false;
            Serial.println("[mqtt] дедлайн закрытия, применяю новые настройки");
            brokerApply(pendingHost_, pendingPort_, pendingUser_, pendingPass_);
        } else {
            return;
        }
        // Пароль больше не нужен в промежуточном буфере
        memset(pendingPass_, 0, sizeof(pendingPass_));
        return;
    }

    // Штатный ребут из веб-морды: закрываем MQTT заранее, HA сразу видит
    // offline. DISCONNECT прокачивает внутренняя задача библиотеки;
    // рестарт не раньше WEB_SAVE_REBOOT_DELAY_MS из net.cpp
    if (!gracefulStop_ && net().isRestartPending()) {
        gracefulStop_ = true;
        if (client_.connected()) {
            if (client_.publish(willTopicBuf_, 1, true, "offline") == 0) {
                logPubFail("avail");
            }
            client_.disconnect();
        }
        Serial.println("[mqtt] аккуратное закрытие перед перезагрузкой");
    }

    // Применение команд, поставленных задачей библиотеки. loopTask -
    // единственный владелец cfg/effs/ленты.
    applyQueuedCommands();

    // В режиме настройки (AP) и до подключения WiFi MQTT молчит
    if (!wifi::isOnline() || gracefulStop_) {
        return;
    }

    // Пустой хост: брокер не задан, MQTT неактивен. Флаг не копим -
    // публикация все равно случится в onConnect
    if (hostBuf_[0] == '\0') {
        stateDirty_ = false;
        return;
    }

    // Реконнект: соединение ставится неблокирующим connect() (пакет в
    // очередь), движок - внутренняя задача. Бэкофф удваивается только по
    // факту onDisconnect.
    if (!client_.connected()) {
        // Брокер отключен: флаг сбрасываем, onConnect перегонит все
        stateDirty_ = false;
        if (WiFi.status() == WL_CONNECTED && (int32_t)(now - nextRetryMs_) >= 0) {
            Serial.println("[mqtt] попытка подключения");
            lastAttemptFailed_ = false;
            // Q1: одна попытка = один лог. connect() неблокирующий: он
            // лишь ставит заявку в очередь движка, connected() станет
            // true только из колбека, поэтому без взвода таймера каждый
            // следующий проход loop снова входил в условие и печатал
            // вторую "попытку" (и ставил вторую заявку в очередь).
            // Взводим интервал при любом исходе постановки: реальный
            // итог попытки перевзведет его колбеком (onConnect
            // сбрасывает бэкофф, onDisconnect ставит интервал с
            // удвоением до 60 с), семантика бэкоффа 5-60 с не меняется
            client_.connect();
            nextRetryMs_ = now + retryMs_;
        }
        return;
    }

    // Периодическая перепубликация состояний: защита от потерянных сообщений
    if ((int32_t)(now - nextHeartbeatMs_) >= 0) {
        nextHeartbeatMs_ = now + (uint32_t)MQTT_HEARTBEAT_S * 1000;
        publishAll();
        // температура - своя механика (дельта/принудилка), клики
        // управления ее не публикуют
        publishTemp(now);
    }

    // Изменения извне (веб-морда, кнопка, автосмена, сон): перепубликация
    // на первом же проходе loop, задержка не больше миллисекунд
    if (stateDirty_) {
        stateDirty_ = false;
        publishAll();
    }
}

// ----------------------------------------------------------------------------
// Колбэки espMqttClient (контекст внутренней задачи библиотеки)
// ----------------------------------------------------------------------------

void Mqtt::onConnect(bool sessionPresent) {
    (void)sessionPresent;
    // Подключились: сброс бэкоффа и ошибки к старту
    retryMs_ = MQTT_RETRY_MS;
    lastAttemptFailed_ = false;

    Serial.print("[mqtt] подключен, ");
    Serial.print(hostBuf_);
    Serial.print(":");
    Serial.println(brokerPort_);

    // Явная доступность: перекрывает retained "offline" после LWT
    if (client_.publish(willTopicBuf_, 1, true, "online") == 0) {
        logPubFail("avail");
    }
    // Подписка на команды всех полей: qos 1, чтобы не потерять.
    // kFieldNames имеет FIELD_PUB_COUNT записей: дальше выход за
    // границы таблицы
    char topic[MQTT_TOPIC_MAX];
    for (uint8_t f = 0; f < FIELD_PUB_COUNT; ++f) {
        snprintf(topic, sizeof(topic), "%s/%s/set", clientIdBuf_,
                 kFieldNames[f]);
        client_.subscribe(topic, 1);
    }
    publishDiscovery();
    publishAll();
    // A18/A22: разовая фоновая добивка ПОСЛЕ живого состояния нового
    // устройства: при отказе посреди чистки все новое уже опубликовано.
    // NVS из колбека не трогается - флаг по факту успеха запишет
    // loopTask в update, повтор публикаций - на следующем коннекте
    cleanupOldBaseTopics(&client_);
}

void Mqtt::onDisconnect(espMqttClientTypes::DisconnectReason reason) {
    // Штатное закрытие (смена брокера из веб-морды, ребут): это не
    // ошибка сети - бэкофф не наращиваем, состояние HA не трогаем.
    // Retained "offline" уже опубликован перед disconnect()
    if (gracefulStop_ || brokerRestartPending_) {
        return;
    }
    Serial.print("[mqtt] отключен: ");
    // строка причины - библиотечная функция espMqttClient
    Serial.println(espMqttClientTypes::disconnectReasonToString(reason));
    lastAttemptFailed_ = true;

    // Бэкофф: следующий интервал по текущему значению, удвоение капится ДО
    // записи - последовательность 5, 10, 20, 40, 60, 60 с
    nextRetryMs_ = millis() + retryMs_;
    retryMs_ = (retryMs_ * 2 < MQTT_RETRY_MAX_MS) ? retryMs_ * 2
                                                  : MQTT_RETRY_MAX_MS;
}

void Mqtt::onMessage(const espMqttClientTypes::MessageProperties& properties,
                     const char* topic, const uint8_t* payload, size_t len,
                     size_t index, size_t total) {
    // Фрагментированные сообщения не собираем
    if (index != 0 || len != total) {
        return;
    }
    // Retained-команды игнорируем: сохраненная с retain команда иначе
    // применялась бы заново после каждого реконнекта
    if (properties.retain) {
        return;
    }
    // Топик обязан быть <base>/<имя>/set. База несет суффикс MAC (A10):
    // буфер префикса обязан вмещать ее целиком (раньше был char[16],
    // меньше новой базы)
    char prefix[sizeof(clientIdBuf_)];
    snprintf(prefix, sizeof(prefix), "%s/", clientIdBuf_);
    const size_t prefixLen = strlen(prefix);
    if (strncmp(topic, prefix, prefixLen) != 0) {
        return;
    }
    const char* suffix = topic + prefixLen;
    const size_t suffixLen = strlen(suffix);
    if (suffixLen < 5 || strcmp(suffix + suffixLen - 4, "/set") != 0) {
        return;
    }
    // Имя поля между префиксом и "/set"
    char fieldName[16];
    const size_t nameLen = suffixLen - 4;
    if (nameLen >= sizeof(fieldName)) {
        return;  // неизвестное поле с длинным именем
    }
    memcpy(fieldName, suffix, nameLen);
    fieldName[nameLen] = '\0';

    // Поиск только по таблице публичных полей (FIELD_PUB_COUNT записей)
    uint8_t field = FIELD_COUNT;
    for (uint8_t f = 0; f < FIELD_PUB_COUNT; ++f) {
        if (strcmp(fieldName, kFieldNames[f]) == 0) {
            field = f;
            break;
        }
    }
    if (field >= FIELD_PUB_COUNT) {
        return;  // подписок на такое поле нет, быть не должно
    }

    // payload не завершен нулем: копируем в локальный буфер задачи.
    // MQTT_PAYLOAD_MAX: имя эффекта до 25 символов + терминатор, длиннее -
    // мусор.
    char text[MQTT_PAYLOAD_MAX];
    if (len >= sizeof(text)) {
        // Слишком длинная команда: откат HA свежим состоянием
        pushCmd(FIELD_REPUBLISH, 0);
        return;
    }
    memcpy(text, payload, len);
    text[len] = '\0';

    // Разбор значения по типу поля. Пустая строка, мусор после числа
    // или выход из диапазона - не применяем, в очередь уходит
    // REPUBLISH: loop перегонит состояние, HA откатит (strtol с endptr
    // ловит и пустой ввод, и хвостовой мусор вроде "12x").
    switch (field) {
        case FIELD_POWER:
        case FIELD_FAV:
        case FIELD_AUTOCH:
        case FIELD_RNDCH:
        case FIELD_TURNOFF: {
            uint16_t v;
            if (strcmp(text, "ON") == 0) {
                v = 1;
            } else if (strcmp(text, "OFF") == 0) {
                v = 0;
            } else {
                v = 0;
                field = FIELD_REPUBLISH;
            }
            pushCmd(field, v);
            return;
        }
        case FIELD_BRIGHT:
        case FIELD_SCALE:
        case FIELD_SPEED: {
            char* end = nullptr;
            const long v = strtol(text, &end, 10);
            if (end == text || *end != '\0' || v < 0 || v > 255) {
                pushCmd(FIELD_REPUBLISH, 0);
                return;
            }
            pushCmd(field, (uint16_t)v);
            return;
        }
        case FIELD_PERIOD:
        case FIELD_OFFTIMER: {
            char* end = nullptr;
            const long v = strtol(text, &end, 10);
            if (end == text || *end != '\0' || v < 1 ||
                v > PERIOD_MAX_MINUTES) {
                pushCmd(FIELD_REPUBLISH, 0);
                return;
            }
            pushCmd(field, (uint16_t)v);
            return;
        }
        case FIELD_LEDAM: {
            char* end = nullptr;
            const long v = strtol(text, &end, 10);
            if (end == text || *end != '\0' || v < 1 || v > LED_MAX) {
                pushCmd(FIELD_REPUBLISH, 0);
                return;
            }
            pushCmd(field, (uint16_t)v);
            return;
        }
        case FIELD_EFFECT: {
            // Имя эффекта (как в options), fallback: число 0-21
            uint16_t idx = 0;
            bool ok = false;
            bool digitsOnly = (text[0] != '\0');
            for (const char* p = text; *p != '\0'; ++p) {
                if (*p < '0' || *p > '9') {
                    digitsOnly = false;
                    break;
                }
            }
            if (digitsOnly) {
                char* end = nullptr;
                const long v = strtol(text, &end, 10);
                if (end != text && *end == '\0' && v >= 0 &&
                    v < EFFECT_COUNT) {
                    idx = (uint16_t)v;
                    ok = true;
                }
            } else {
                for (uint8_t i = 0; i < EFFECT_COUNT; ++i) {
                    if (strcmp(text, EFF_NAMES[i]) == 0) {
                        idx = i;
                        ok = true;
                        break;
                    }
                }
            }
            pushCmd(ok ? field : FIELD_REPUBLISH, idx);
            return;
        }
        case FIELD_NEXT:
        case FIELD_PREV:
            // Любой payload (например PUSH) - сменить эффект по кругу
            // в соответствующую сторону
            pushCmd(field, 0);
            return;
        default:
            return;
    }
}

// ----------------------------------------------------------------------------
// Очередь команд: постановка из задачи библиотеки, применение в loopTask
// ----------------------------------------------------------------------------

// Кольцо: голова пишет, хвост читает, один слот уходит на разделитель
// пусто/полно (полезная емкость CMD_QUEUE_SIZE-1). При переполнении
// отбрасываем НОВУЮ команду с логом: хвост не трогаем, старые заявки
// дорабатывают; отброшенная откатится свежим состоянием после
// применения очереди.
bool Mqtt::pushCmd(uint8_t field, uint16_t value) {
    const uint8_t next = (uint8_t)((cmdHead_ + 1) % CMD_QUEUE_SIZE);
    if (next == cmdTail_) {
        Serial.println("[mqtt] очередь команд переполнена, команда отброшена");
        return false;
    }
    cmdQueue_[cmdHead_].field = field;
    cmdQueue_[cmdHead_].value = value;
    cmdHead_ = next;
    return true;
}

// ----------------------------------------------------------------------------
// Применение команд (контекст loopTask)
// ----------------------------------------------------------------------------

void Mqtt::applyQueuedCommands() {
    bool changed = false;
    while (cmdTail_ != cmdHead_) {
        const Cmd cmd = cmdQueue_[cmdTail_];
        cmdTail_ = (cmdTail_ + 1) % CMD_QUEUE_SIZE;
        changed = true;
        switch (cmd.field) {
            case FIELD_POWER: {
                cfg.power = (cmd.value == 1);
                if (!cfg.power) {
                    effects::showBlack();
                } else {
                    switcher::onPowerOn();
                }
                settings::saveCfg();
                break;
            }
            case FIELD_BRIGHT:
                cfg.bright = (uint8_t)cmd.value;
                settings::saveCfg();
                break;
            case FIELD_EFFECT:
                curEff = (uint8_t)cmd.value;
                // выбор эффекта вручную обнуляет отсчет автосмены
                switcher::restartAuto();
                break;
            case FIELD_SCALE:
                effs[curEff].scale = (uint8_t)cmd.value;
                settings::saveEffs();
                break;
            case FIELD_SPEED:
                effs[curEff].speed = (uint8_t)cmd.value;
                settings::saveEffs();
                break;
            case FIELD_FAV:
                // "Минимум одна звезда": снятие последней звезды
                // отклоняется сеттером; состояние не меняется,
                // завершающий publishAll перегонит текущее значение -
                // HA откатит селектор
                switcher::setFav(cmd.value == 1);
                break;
            case FIELD_AUTOCH:
                switcher::setAutoCh(cmd.value == 1);
                break;
            case FIELD_RNDCH:
                switcher::setRndCh(cmd.value == 1);
                break;
            case FIELD_PERIOD:
                switcher::setPeriod(cmd.value);
                break;
            case FIELD_TURNOFF:
                switcher::setTurnOff(cmd.value == 1);
                break;
            case FIELD_OFFTIMER:
                switcher::setOffTimer(cmd.value);
                break;
            case FIELD_LEDAM:
                // при живой калибровке лентой владеет calib (как 409 в
                // /api/ledam): команду не применяем, завершающий
                // publishAll откатит селектор HA текущим значением
                if (!calib::active()) {
                    effects::applyLedAm(cmd.value);
                    settings::saveCfg();
                }
                break;
            case FIELD_NEXT:
                // ручной путь: безусловный шаг, без fav-фильтра (U67)
                switcher::manualNext();
                break;
            case FIELD_PREV:
                switcher::manualPrev();
                break;
            case FIELD_REPUBLISH:
            default:
                // мусорная команда: состояние перегонит завершающий
                // publishAll ниже
                break;
        }
    }
    if (changed) {
        // Свои правки перегонит publishAll ниже; сеттеры switcher по
        // пути ставят markDirty - этот флаг уже покрыт публикацией
        stateDirty_ = false;
        publishAll();
    }
}

// ----------------------------------------------------------------------------
// Публикации
// ----------------------------------------------------------------------------

void Mqtt::logPubFail(const char* what) {
    Serial.print("[mqtt] pub fail ");
    Serial.println(what);
}

void Mqtt::publishAll() {
    if (!client_.connected()) {
        return;
    }
    // Все state-топики разом: единая точка публикации состояния.
    // next/prev - только команды, state-топиков у них нет: цикл до
    // FIELD_NEXT - первого командного поля.
    // Топики и payload строятся в стеке вызвавшей задачи: publishAll
    // зовется и из loop, и из onConnect, стеки раздельные.
    char topic[MQTT_TOPIC_MAX];
    char val[MQTT_PAYLOAD_MAX];
    for (uint8_t f = 0; f < FIELD_NEXT; ++f) {
        if (!fieldStatePayload(f, val, sizeof(val))) {
            continue;
        }
        snprintf(topic, sizeof(topic), "%s/%s/state", clientIdBuf_,
                 kFieldNames[f]);
        if (client_.publish(topic, 1, true, val) == 0) {
            logPubFail(topic);
        }
    }
}

// Температура кристалла: чистое state-поле (таблица полей, подписки и
// команды его не знают). Публикация только из heartbeat-ветки update:
// при дельте MQTT_TEMP_DELTA_C от последней отправленной либо раз в
// MQTT_TEMP_FORCE_S принудительно. NAN сенсора - тихий пропуск.
void Mqtt::publishTemp(uint32_t nowMs) {
    if (!client_.connected()) {
        return;
    }
    const float t = temperatureRead();
    if (isnan(t)) {
        return;  // сенсор не ответил: мусор в топик не уходит
    }
    const bool force = (uint32_t)(nowMs - lastTempPubMs_) >=
                       (uint32_t)MQTT_TEMP_FORCE_S * 1000;
    if (!isnan(lastTempPublished_) && !force &&
        fabsf(t - lastTempPublished_) < MQTT_TEMP_DELTA_C) {
        return;
    }
    char topic[MQTT_TOPIC_MAX];
    char val[16];
    snprintf(topic, sizeof(topic), "%s/temp/state", clientIdBuf_);
    snprintf(val, sizeof(val), "%.1f", t);
    if (client_.publish(topic, 1, true, val) == 0) {
        logPubFail(topic);
        return;
    }
    lastTempPublished_ = t;
    lastTempPubMs_ = nowMs;
}

namespace {

// Описание сущности HA discovery. extra - готовый кусок JSON, начинающийся
// с запятой (например ",\"min\":0,\"max\":255,\"step\":5"), или пустой.
struct DiscEntry {
    const char* comp;   // switch / number / select / button / sensor
    const char* field;  // имя поля (суффикс топика и uniq_id)
    const char* name;   // человекочитаемое имя сущности
    const char* extra;  // дополнительные ключи (min/max/step/options)
};

bool publishOneDiscovery(espMqttClient* client, const char* base,
                         const DiscEntry& e) {
    char topic[MQTT_DISC_TOPIC_MAX];
    snprintf(topic, sizeof(topic), "homeassistant/%s/%s/%s/config", e.comp,
             base, e.field);

    // button не имеет stat_t и retain: только команда. sensor - чистое
    // state-поле без cmd_t (таблица полей, подписки и команды temp не
    // знают), e.extra идет после retain, как у остальных. Остальные
    // компоненты - команда + состояние.
    int len;
    if (strcmp(e.comp, "button") == 0) {
        len = snprintf(s_discBuf, sizeof(s_discBuf),
                       "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\","
                       "\"cmd_t\":\"%s/%s/set\",\"avty_t\":\"%s/avail\","
                       "\"dev\":{\"ids\":[\"%s\"],\"name\":\"GTwinkle\","
                       "\"mf\":\"Rotten Mechanism\",\"mdl\":\"GyverTwink v2\",\"sw\":\"%s\"}}",
                       e.name, base, e.field, base, e.field, base,
                       base, FW_VERSION);
    } else if (strcmp(e.comp, "sensor") == 0) {
        len = snprintf(s_discBuf, sizeof(s_discBuf),
                       "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\","
                       "\"stat_t\":\"%s/%s/state\",\"avty_t\":\"%s/avail\","
                       "\"retain\":true%s,"
                       "\"dev\":{\"ids\":[\"%s\"],\"name\":\"GTwinkle\","
                       "\"mf\":\"Rotten Mechanism\",\"mdl\":\"GyverTwink v2\",\"sw\":\"%s\"}}",
                       e.name, base, e.field, base, e.field, base,
                       e.extra, base, FW_VERSION);
    } else {
        len = snprintf(s_discBuf, sizeof(s_discBuf),
                       "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\","
                       "\"cmd_t\":\"%s/%s/set\",\"stat_t\":\"%s/%s/state\","
                       "\"avty_t\":\"%s/avail\",\"retain\":true%s,"
                       "\"dev\":{\"ids\":[\"%s\"],\"name\":\"GTwinkle\","
                       "\"mf\":\"Rotten Mechanism\",\"mdl\":\"GyverTwink v2\",\"sw\":\"%s\"}}",
                       e.name, base, e.field, base, e.field, base,
                       e.field, base, e.extra, base, FW_VERSION);
    }
    if (len < 0 || (size_t)len >= sizeof(s_discBuf)) {
        Serial.println("[mqtt] ВНИМАНИЕ: усечение discovery буфера");
        return false;
    }
    return client->publish(topic, 1, true, s_discBuf) != 0;
}

}  // namespace

void Mqtt::publishDiscovery() {
    if (!client_.connected()) {
        return;
    }
    // A11: max периода и числа диодов - из PERIOD_MAX_MINUTES и LED_MAX,
    // чтобы ограничения discovery не разъезжались с валидацией команд.
    // kEntries локальный: extra ссылается на стековые строки ниже
    char extraPeriod[MQTT_DISC_EXTRA_MAX];
    char extraOffTimer[MQTT_DISC_EXTRA_MAX];
    char extraLedAm[MQTT_DISC_EXTRA_MAX];
    snprintf(extraPeriod, sizeof(extraPeriod),
             ",\"min\":1,\"max\":%u,\"step\":1", (unsigned)PERIOD_MAX_MINUTES);
    snprintf(extraOffTimer, sizeof(extraOffTimer),
             ",\"min\":1,\"max\":%u,\"step\":1", (unsigned)PERIOD_MAX_MINUTES);
    snprintf(extraLedAm, sizeof(extraLedAm),
             ",\"min\":1,\"max\":%u,\"step\":1", (unsigned)LED_MAX);
    const DiscEntry kEntries[] = {
        {"switch", "power", "Питание", ""},
        {"number", "bright", "Яркость", ",\"min\":0,\"max\":255,\"step\":5"},
        {"select", "effect", "Эффект", nullptr},  // options подставляются ниже
        {"number", "scale", "Масштаб", ",\"min\":0,\"max\":255,\"step\":5"},
        {"number", "speed", "Скорость", ",\"min\":0,\"max\":255,\"step\":5"},
        {"switch", "fav", "Избранное (текущий)", ""},
        {"button", "next", "Следующий эффект", ""},
        {"button", "prev", "Предыдущий эффект", ""},
        {"switch", "autoch", "Автосмена", ""},
        {"switch", "rndch", "Случайная смена", ""},
        {"number", "period", "Период смены", extraPeriod},
        {"switch", "turnoff", "Таймер сна", ""},
        {"number", "offtimer", "Время сна", extraOffTimer},
        {"number", "ledam", "Число диодов", extraLedAm},
        // temp - sensor: чистое state-поле, без команды и подписки
        // (механика дельты/принуждения - publishTemp). state_class
        // measurement обязателен для device_class temperature в HA
        // (график/статистика сенсора). Имя "Температура чипа" - чисто
        // отображаемое: топики, uniq_id и dev.ids не меняются
        {"sensor", "temp", "Температура чипа",
         ",\"device_class\":\"temperature\","
         "\"state_class\":\"measurement\",\"unit_of_measurement\":\"°C\""},
    };
    const size_t count = sizeof(kEntries) / sizeof(kEntries[0]);
    for (size_t i = 0; i < count; ++i) {
        if (kEntries[i].extra == nullptr) {
            // select/effect: options собираются в стеке (22 имени)
            char optionsExtra[MQTT_OPTIONS_EXTRA_MAX];
            snprintf(optionsExtra, sizeof(optionsExtra), ",\"options\":[%s]",
                     s_optionsBuf);
            DiscEntry e = kEntries[i];
            e.extra = optionsExtra;
            if (!publishOneDiscovery(&client_, clientIdBuf_, e)) {
                logPubFail("discovery effect");
            }
            continue;
        }
        if (!publishOneDiscovery(&client_, clientIdBuf_, kEntries[i])) {
            logPubFail("discovery");
            return;  // буфер усечен: дальше идти бессмысленно
        }
    }
    Serial.println("[mqtt] discovery опубликован");
}
