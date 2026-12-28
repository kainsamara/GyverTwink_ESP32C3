#pragma once

#include <Arduino.h>
#include <espMqttClient.h>
#include <stdint.h>

#include "config.h"

// MQTT для Home Assistant по образцу BusyBar (espMqttClient 1.7.3).
// Движок протокола - ВНУТРЕННЯЯ задача espMqttClient: она сама качает
// TCP/MQTT. Из loop() НИКОГДА не зовется client_.loop() - двойная
// прокачка из двух задач давала гонки. Все колбэки приходят из задачи
// библиотеки; команды не применяются там же, а ставятся в очередь и
// применяются в loop (loopTask - единственный владелец cfg/effs/ленты).
// Топики: <base>/avail (LWT "offline", явный retained "online"),
// <base>/<параметр>/state (qos 1, retained) и <base>/<параметр>/set.
// Значения в payload сырым текстом: ON/OFF или число; эффект - имя из
// EFF_NAMES (число 0-21 принимается как fallback). Discovery (JSON,
// retained) публикуется при каждом коннекте: switch/number/select/button
// на каждое поле управления плюс sensor temp (чистое состояние, без
// команды).
// espMqttClient хранит СЫРЫЕ указатели на строки сеттеров - все строки
// живут в стабильных буферах-членах класса.
class Mqtt {
public:
    void begin();
    void update();  // неблокирующий вызов из loop

    // Единая точка публикации состояния: все state-топики разом
    // (включая effect/scale/speed/fav). Безопасна при отключенном
    // клиенте - просто ничего не делает.
    void publishAll();

    // Применить настройки брокера из веб-морды БЕЗ перезагрузки:
    // при живой сессии - retained "offline" на avail и аккуратное
    // закрытие, затем (по disconnected() или дедлайну в update) новые
    // setServer/setCredentials и немедленная попытка подключения.
    // При пустом хосте MQTT отключается.
    void applyBrokerSettings(const char* host, uint16_t port, const char* user,
                             const char* pass);

    // Отметить изменение состояния извне (веб-морда, кнопка, автосмена,
    // сон): update() перепубликует все state-топики при первой возможности
    // (меньше секунды при живом брокере). При отключенном брокере флаг
    // сбрасывается - публикация все равно случится в onConnect.
    void markDirty() { stateDirty_ = true; }

    // Машиное состояние для /api/state: not_configured/connecting/
    // connected/error
    const char* stateCode() const;

private:
    void onConnect(bool sessionPresent);
    void onDisconnect(espMqttClientTypes::DisconnectReason reason);
    void onMessage(const espMqttClientTypes::MessageProperties& properties,
                   const char* topic, const uint8_t* payload, size_t len,
                   size_t index, size_t total);
    // Публикация discovery всех сущностей (вызывается из onConnect)
    void publishDiscovery();
    // Температура кристалла: топик <base>/temp/state (чистое
    // state-поле - вне таблицы полей, подписок и команд). Вызов -
    // только из heartbeat-ветки update: публикация при дельте
    // MQTT_TEMP_DELTA_C либо принудительно раз в MQTT_TEMP_FORCE_S
    void publishTemp(uint32_t nowMs);
    // Лог отказа публикации (возврат 0 из publish)
    void logPubFail(const char* what);
    // Заполнение буферов брокера и повторные setServer/setCredentials.
    // Вызывается из begin (значения из NVS) и из applyBrokerSettings.
    void brokerApply(const char* host, uint16_t port, const char* user,
                     const char* pass);

    // Применение очереди команд (контекст loop)
    void applyQueuedCommands();
    // Постановка команды в очередь (контекст задачи библиотеки). При
    // заполнении новая команда отбрасывается с логом, tail не трогаем.
    bool pushCmd(uint8_t field, uint16_t value);

    espMqttClient client_;

    // Стабильные буферы строк сеттеров espMqttClient (сырые указатели!)
    char clientIdBuf_[24];
    char willTopicBuf_[48];
    // Настройки брокера: тоже стабильные буферы, время жизни - весь sketch
    char hostBuf_[MQTT_HOST_LEN + 1];
    char userBuf_[MQTT_USER_LEN + 1];
    char passBuf_[MQTT_PASS_LEN + 1];
    uint16_t brokerPort_ = 0;
    // Новые настройки, ожидающие закрытия сессии (перезапуск брокера)
    char pendingHost_[MQTT_HOST_LEN + 1];
    char pendingUser_[MQTT_USER_LEN + 1];
    char pendingPass_[MQTT_PASS_LEN + 1];
    uint16_t pendingPort_ = 0;

    // Поля, разделяемые между loopTask и задачей библиотеки (volatile).
    // Одноядерный C3: записи байт/выровненных слов безопасны, для
    // многоядерных ESP32 нужен std::atomic.
    volatile uint32_t nextRetryMs_ = 0;
    volatile uint32_t retryMs_ = 0;
    // Периодическая перепубликация состояния (только loopTask)
    uint32_t nextHeartbeatMs_ = 0;
    // Температура (только loopTask): последнее отправленное значение
    // и метка его публикации - механика дельты и принуждения в
    // publishTemp. NAN = ничего не отправлено (первая публикация
    // уходит сразу)
    float lastTempPublished_ = NAN;
    uint32_t lastTempPubMs_ = 0;
    // Перезапуск брокера: ждем закрытия сессии, затем новые настройки
    volatile bool brokerRestartPending_ = false;
    uint32_t brokerDeadlineMs_ = 0;
    // Закрытие перед штатным ребутом из веб-морды
    volatile bool gracefulStop_ = false;
    // Ошибка последней попытки подключения (для stateCode)
    volatile bool lastAttemptFailed_ = false;

    // Очередь команд из задачи библиотеки в loop. Кольцо на CMD_QUEUE_SIZE
    // слотов (один уходит на разделитель пусто/полно, полезная емкость 15):
    // поле (индекс в таблице полей) + значение.
    struct Cmd {
        uint8_t field;
        uint16_t value;
    };
    static constexpr uint8_t CMD_QUEUE_SIZE = 16;
    Cmd cmdQueue_[CMD_QUEUE_SIZE];
    volatile uint8_t cmdHead_ = 0;  // пишет задача библиотеки
    volatile uint8_t cmdTail_ = 0;  // читает loopTask
    // Внешние изменения состояния (веб/кнопка/автосмена/сон): все писатели
    // живут в loopTask, гонок нет
    volatile bool stateDirty_ = false;
};

// Доступ к единственному экземпляру (определен в main.cpp)
Mqtt& mqtt();
