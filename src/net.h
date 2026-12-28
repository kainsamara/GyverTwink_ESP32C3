#pragma once

#include <Arduino.h>
#include <WebServer.h>
#include <stdint.h>

#include "config.h"

// Веб-морда гирлянды (WebServer.h, порт 80).
// GET / - единая страница управления на русском: статус, питание,
// яркость, выбор эффекта, масштаб/скорость, избранное, автосмена, сон,
// число диодов, настройка WiFi и MQTT, обновление прошивки.
// Состояние обновляется опросом GET /api/state раз в несколько секунд.
// Действия - POST /api/*: применяют изменение, сохраняют в NVS.
// GET /scan - список сетей (асинхронный скан), POST /save - креды WiFi:
// из портала - живое подключение без перезагрузки, из работающей сети -
// отложенная перезагрузка; POST /mqtt - сохранить настройки брокера
// (применяются сразу, без перезагрузки), POST /update - OTA-аплоад
// образа (multipart, Update ядра; во время записи рендер эффектов
// стоит, см. state.h otaActive).
// Проверки: Host против адресов интерфейсов и имени mDNS (DNS rebinding),
// для POST дополнительно сверка Origin/Referer (CSRF).
class Net {
public:
    void begin();
    void update();  // вызов из loop()

    // Ожидается ли перезагрузка после сохранения настроек из веб-морды.
    // Зная это, MQTT закрывает соединение заранее, чтобы DISCONNECT ушел
    // к брокеру до отключения WiFi.
    bool isRestartPending() const { return savePendingReboot_; }

private:
    enum class ScanPhase : uint8_t { Idle, Running, Ready };

    void registerHandlers();
    void handleSave();
    void handleMqttSave();
    void pollScan(uint32_t nowMs);
    void buildScanJson(int16_t networkCount);
    // Баннер после редиректа: ?saved=mqtt. НЕ const (A17): метод пишет
    // клиенту кусками по мере сборки (chunked); возврат не используется,
    // содержимое уже отправлено к моменту возврата
    String buildPage(bool mqttSaved);
    // Страница подтверждения сохранения WiFi: liveConnect=true - живое
    // подключение из портала (без ребута), false - перезагрузка
    String buildSavedPage(bool liveConnect) const;
    String buildErrorPage(const String& message) const;
    // Разбор целочисленного аргумента "val" (только цифры, диапазон)
    bool parseArgUint(const char* name, long minV, long maxV, long* out) const;

    // Нормализованный Host запроса (без порта, в нижнем регистре)
    String requestHost() const;
    // Host совпадает с адресом интерфейса или именем mDNS
    bool requestHostOk() const;
    // Для POST дополнительно сверяет Origin/Referer с Host (CSRF);
    // GET без Origin допускается (прямые заходы по IP)
    bool requestAuthorized(bool isPost);

    WebServer server_{WEB_PORT};
    // Асинхронный скан сетей для списка в веб-морде
    ScanPhase scanPhase_ = ScanPhase::Idle;
    uint32_t scanStartMs_ = 0;
    String scanJson_;
    // Отложенная перезагрузка после сохранения WiFi или OTA-аплоада
    bool savePendingReboot_ = false;
    uint32_t rebootAtMs_ = 0;
    // Прошел ли POST /update проверки (CSRF/Host/калибровка) и пишем ли
    // образ; сбрасывается на старте каждого аплоада
    bool updateAccepted_ = false;
    // Результат Update.end(true) ветки END upload-колбека: только он
    // решает, удался ли аплоад. isRunning() после end() всегда false и
    // признаком отказа быть не может
    bool updateOk_ = false;
    // Отказ Update.begin (нет OTA-раздела или свободной памяти) в START
    // upload-колбека: финальный колбек по нему отвечает 500 с честной
    // причиной, а не 403 auth-отказом с чужим текстом; сбрасывается
    // вместе с остальными флагами на старте каждой попытки
    bool updateBeginFail_ = false;
};

// Доступ к единственному экземпляру (определен в main.cpp)
Net& net();
