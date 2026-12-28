#include "wifimgr.h"

#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WiFi.h>

#include <esp_mac.h>
#include <esp_wifi.h>

#include <atomic>

#include "lwip/igmp.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"

#include "calib.h"
#include "config.h"
#include "effects.h"
#include "settings.h"
#include "state.h"

namespace wifi {

// ============================================================================
// FSM подключения (перенос отработки отказов из hexaddon, та же плата;
// логика та же, обвязка под этот проект):
// Connecting -> Online -> Connecting (борьба: directed-окна, эскалация)
// -> Portal (AP-only, периодические STA-окна) -> PortalSta -> Online.
// FSM обслуживается целиком из loopTask (update); WiFi EVENT task
// пишет только статистику обрывов через атомики.
// ============================================================================

enum class State : uint8_t { Idle, Connecting, Online, Portal, PortalSta };

static State state_ = State::Idle;
// вход в состояние: окно статусной индикации отсчитывается от этой
// метки (переходы ВНУТРИ портала ее не трогают - окно одно на портал)
static uint32_t stateMs_ = 0;
// старт текущей STA-попытки: таймаут тишины WIFI_STA_TIMEOUT_MS
static uint32_t attemptMs_ = 0;
// true, пока это первое подключение после старта: неудача первого
// подключения дает красную вспышку, рантаймные потери воюют молча
static bool initialConnect_ = true;

// Статистика обрывов. Пишутся WiFi EVENT task (onStaDisconnected),
// читаются и сбрасываются loopTask: атомики, чтобы компилятор не
// кэшировал значение по проходам цикла и не рвал инкремент. Relaxed
// достаточно - это статистика, другого состояния через них нет.
static std::atomic<uint8_t> failCount_{0};  // подряд отвергнутые попытки STA
static std::atomic<uint8_t> lastDisc_{0};  // код причины последнего разрыва

// directed-фолбэк: скан всех каналов + коннект по BSSID/каналу
static bool directedScanning_ = false;
static uint32_t directedScanMs_ = 0;  // старт directed-скана
static uint32_t directedNextMs_ = 0;  // троттл следующего directed-окна
static uint8_t directedTries_ = 0;    // окон с последнего успеха/портала
// защелка одноразового лога отложенного окна: гейт занятого радио
// стреляет на КАЖДОМ проходе update - без защелки строка лилась бы
// спамом все окно занятости (до 30 с)
static bool directedDeferred_ = false;

// арбитраж радио: метка старта скана веб-морды (noteWebScan из /scan в
// net.cpp). На биты ядра полагаться нельзя: в ядре 3.3.13 бит SCANNING
// живет до 60 с (свой внутренний таймаут), а морда сбрасывает его сама
// на ~12 с (WIFI_SCAN_TIMEOUT_MS) - оба не говорят, когда драйвер
// РЕАЛЬНО отпустил радио. Честное окно занятости считаем от метки
// старта (WIFI_SCAN_STALE_MS).
static uint32_t webScanMs_ = 0;

// STA-окно из портала: конец окна (PortalSta) и грейс точки после
// успеха (0 - грейса нет)
static uint32_t windowEndMs_ = 0;
static uint32_t portalGraceMs_ = 0;
// отложенный старт STA после /save: directed-скан только что остановлен
// (esp_wifi_scan_stop), драйверу нужно осесть до нового begin
static uint32_t staPendingMs_ = 0;
// имя точки портала: AP_SSID + 4 hex последних байтов MAC (собирается в
// enterPortal в момент поднятия softAP): две гирлянды рядом не
// склеиваются при одновременной настройке
static String apSsid_;
// softAP поднялся: false - все ретраи не удались (веб-морды в портале
// нет, но FSM продолжает жить и пробует STA)
static bool apUp_ = false;

// mDNS: стек создан и живет; НЕ рвется ни при обрывах, ни в портале
static bool mdnsUp_ = false;
// защелка мягкого ре-анонса mDNS: взводится при живом STA, сбрасывается
// на каждом проходе без сети - ре-анонс срабатывает один раз на
// РЕКОННЕКТ (на первом коннекте mDNS еще не поднят, ветка молчит)
static bool prevConn_ = false;

// Captive DNS портала: wildcard-ответы на любые имена ведут на страницу
// настроек. В этой версии ядра DNSServer построен на AsyncUDP (пакеты
// обрабатывает его колбэк), processNextRequest - пустая заглушка
// совместимости; вызов оставлен по образцу классических версий.
static DNSServer s_dns;

// Ре-ассерт потолка TX-мощности (после каждого mode/begin/softAP и раз
// в WIFI_TX_CHECK_MS из update): WiFi-стек имеет привычку сбрасывать
// лимит после смен режимов и рестартов
static uint32_t txCheckMs_ = 0;

// Вспышка статуса (успех/ошибка): волна яркости 20..200..20 по шагам 20 мс,
// всего 20 шагов (~400 мс). Владеет лентой до конца последовательности.
static bool seqOn_ = false;
static int8_t seqStep_ = 0;
static CRGB seqColor_ = CRGB::Black;
static uint32_t seqMs_ = 0;

// ----------------------------------------------------------------------------
// Журнал переходов FSM: молчаливый Connecting был адом диагностики
// ----------------------------------------------------------------------------

static const char* stateName(State s) {
    switch (s) {
        case State::Idle: return "старт";
        case State::Connecting: return "подключение";
        case State::Online: return "онлайн";
        case State::Portal: return "портал";
        case State::PortalSta: return "портал+STA";
    }
    return "?";
}

static void setState(State s, const char* why) {
    if (state_ == s) {
        return;
    }
    // переходы внутри портала (окно STA и обратно) не перезапускают окно
    // индикации: оно отсчитывается от ВХОДА в портал
    const bool portalInternal =
        (state_ == State::Portal || state_ == State::PortalSta) &&
        (s == State::Portal || s == State::PortalSta);
    Serial.print("[wifi] -> ");
    Serial.print(stateName(s));
    Serial.print(" (");
    Serial.print(why);
    Serial.println(")");
    state_ = s;
    if (!portalInternal) {
        stateMs_ = millis();
    }
}

// ----------------------------------------------------------------------------
// Маппинг/ре-ассерт TX-мощности
// ----------------------------------------------------------------------------

// Маппинг dBm на дискретные ступени wifi_power_t: стек принимает только
// фиксированные уровни, дробное значение округляется вниз к ближайшей
static wifi_power_t txPowerLevel(float dbm) {
    if (dbm >= 19.25f) return WIFI_POWER_19_5dBm;
    if (dbm >= 18.75f) return WIFI_POWER_19dBm;
    if (dbm >= 17.75f) return WIFI_POWER_18_5dBm;
    if (dbm >= 16) return WIFI_POWER_17dBm;
    if (dbm >= 14) return WIFI_POWER_15dBm;
    if (dbm >= 12) return WIFI_POWER_13dBm;
    if (dbm >= 10) return WIFI_POWER_11dBm;
    if (dbm >= 8) return WIFI_POWER_8_5dBm;
    if (dbm >= 6) return WIFI_POWER_7dBm;
    if (dbm >= 3.5f) return WIFI_POWER_5dBm;
    if (dbm >= 1) return WIFI_POWER_2dBm;
    return WIFI_POWER_MINUS_1dBm;
}

// Применить потолок TX-мощности. Рассинхрон со стеком виден в логе.
static void txApply() {
    const wifi_power_t lvl = txPowerLevel(WIFI_TX_POWER_DBM);
    if (WiFi.getTxPower() != lvl) {
        if (!WiFi.setTxPower(lvl)) {
            Serial.println("[wifi] установка мощности TX не удалась");
        } else {
            Serial.println("[wifi] мощность TX восстановлена");
        }
    }
}

// ----------------------------------------------------------------------------
// Статусная индикация лентой (гейты cfg.power - фикс A1)
// ----------------------------------------------------------------------------

static void startSeq(const CRGB& color) {
    // При выключенном питании вспышка не запускается вовсе (A1): ночной
    // реконнект роутера не должен зажигать ленту. Незавершенную вспышку
    // (питание выключили в середине) гасит seqRender на первом же тике
    if (!cfg.power) {
        seqOn_ = false;
        return;
    }
    seqOn_ = true;
    seqStep_ = 0;
    seqColor_ = color;
    seqMs_ = millis();
}

// Окно статусной индикации лентой: первые WIFI_INDICATE_MS после входа
// в состояние и только при включенном питании. После истечения лента
// отдается эффектам (без роутера гирлянда обязана работать).
static bool indicateActive(uint32_t now) {
    return cfg.power &&
           (state_ == State::Connecting || state_ == State::Portal ||
            state_ == State::PortalSta) &&
           (now - stateMs_) < WIFI_INDICATE_MS;
}

// Плавное мигание (как fader оригинала): волна яркости 5..120, шаг 20 мс
static void faderRender(const CRGB& color) {
    static uint32_t tmr = 0;
    static int val = 5;
    static bool dir = true;
    const uint32_t now = millis();
    if ((now - tmr) < 20) {
        return;
    }
    tmr = now;
    val += dir ? 3 : -3;
    if (val >= 120) {
        val = 120;
        dir = false;
    } else if (val <= 5) {
        val = 5;
        dir = true;
    }
    effects::fillShow(color, (uint8_t)val);
}

static void seqRender() {
    if (!seqOn_) {
        return;
    }
    // Питание выключили посреди вспышки: сразу гасим, не доигрываем
    // (черный кадр при выключенном питании безвреден)
    if (!cfg.power) {
        seqOn_ = false;
        effects::showBlack();
        return;
    }
    const uint32_t now = millis();
    if ((now - seqMs_) < 20) {
        return;
    }
    seqMs_ = now;
    // волна: подъем 20..200 на шагах 0-9, спад 200..20 на шагах 10-19
    int val = (seqStep_ < 10) ? (seqStep_ + 1) * 20 : (20 - seqStep_) * 20;
    if (val < 0) {
        val = 0;
    }
    effects::fillShow(seqColor_, (uint8_t)val);
    seqStep_++;
    if (seqStep_ >= 20) {
        seqOn_ = false;
        // при выключенном питании лента остается черной (как fadeBlink)
        if (!cfg.power) {
            effects::showBlack();
        }
    }
}

// ----------------------------------------------------------------------------
// Обрывы STA: причина и счет из события ядра
// ----------------------------------------------------------------------------

// Классификация причин обрыва (код из события ядра).
// Кредитные - проблема НАШИХ кредов: 4WAY_HANDSHAKE_TIMEOUT и AUTH_FAIL -
// неверный пароль, MIC_FAILURE и IE_IN_4WAY_DIFFERS - битый хендшейк.
// Кредитные НИКОГДА не ходят в directed-окна: опечатка в пароле не
// лечится сканом, портал с первой эскалации.
static bool reasonCredential(uint8_t r) {
    return r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
           r == WIFI_REASON_AUTH_FAIL ||
           r == WIFI_REASON_MIC_FAILURE ||
           r == WIFI_REASON_IE_IN_4WAY_DIFFERS;
}

// Средовые - проблема среды, не кредов: BEACON_TIMEOUT и AUTH_EXPIRE -
// роутер ушел/слабый сигнал, NO_AP_FOUND - неверный SSID или сеть
// только 5 ГГц, ASSOC_EXPIRE - ассоциация протухла. Средовые борются
// directed-окнами до WIFI_DIRECTED_MAX_TRIES прежде чем портал выиграет.
static bool reasonEnvironmental(uint8_t r) {
    return r == WIFI_REASON_BEACON_TIMEOUT ||
           r == WIFI_REASON_NO_AP_FOUND ||
           r == WIFI_REASON_AUTH_EXPIRE ||
           r == WIFI_REASON_ASSOC_EXPIRE;
}

// Имя режима аутентификации роутера для журнала ассоциации: диагноз
// PMF/WPA-режима в поле (кандидат нестабильности - mixed WPA2/WPA3)
static const char* authModeName(wifi_auth_mode_t a) {
    switch (a) {
        case WIFI_AUTH_OPEN: return "OPEN";
        case WIFI_AUTH_WEP: return "WEP";
        case WIFI_AUTH_WPA_PSK: return "WPA_PSK";
        case WIFI_AUTH_WPA2_PSK: return "WPA2_PSK";
        case WIFI_AUTH_WPA_WPA2_PSK: return "WPA_WPA2_PSK";
        case WIFI_AUTH_ENTERPRISE: return "ENTERPRISE";
        case WIFI_AUTH_WPA3_PSK: return "WPA3_PSK";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2_WPA3_PSK";
        case WIFI_AUTH_WAPI_PSK: return "WAPI_PSK";
        case WIFI_AUTH_OWE: return "OWE";
        case WIFI_AUTH_WPA3_ENT_192: return "WPA3_ENT_192";
        default: return "?";
    }
}

// Событие ассоциации STA (WiFi EVENT task, не loopTask!): режим
// аутентификации роутера в журнал - главный диагноз PMF/WPA-режима
// при нестабильном подключении ("через раз" на mixed-роутерах)
static void onStaConnected(WiFiEvent_t, WiFiEventInfo_t info) {
    Serial.printf("[wifi] AP authmode: %s\n",
                  authModeName(info.wifi_sta_connected.authmode));
}

// Событие разрыва STA (WiFi EVENT task, не loopTask!). Ядро знает
// точную причину: NO_AP_FOUND - неверный SSID или сеть только 5 ГГц,
// 4WAY_HANDSHAKE_TIMEOUT - неверный пароль, BEACON_TIMEOUT - слабый
// сигнал/роутер ушел. Журналируем вместо гаданий, копим счет отказов.
static void onStaDisconnected(WiFiEvent_t, WiFiEventInfo_t info) {
    const uint8_t r = info.wifi_sta_disconnected.reason;
    // Собственный disconnect() (вход в портал, конец окна) репортит
    // ASSOC_LEAVE - это не отказ попытки и не должен затирать реальную
    // причину (например 4WAY = неверный пароль)
    if (r == WIFI_REASON_ASSOC_LEAVE) {
        return;
    }
    lastDisc_.store(r, std::memory_order_relaxed);
    failCount_.fetch_add(1, std::memory_order_relaxed);
    Serial.printf("[wifi] разрыв STA: %s (%u)\n",
                  WiFi.disconnectReasonName((wifi_err_reason_t)r),
                  (unsigned)r);
}

// ----------------------------------------------------------------------------
// mDNS / IGMP-членство
// ----------------------------------------------------------------------------

// Ре-ассерт IGMP-членства группы mDNS 224.0.0.251. Роутеры с IGMP
// snooping (практически каждый домашний) забывают порт через несколько
// минут без membership-репортов и перестают доставлять входящий
// мультикаст - резолвер жив, но запросов не видит: ".local мертв, IP
// жив". Leave+join выпускает свежий IGMP-репорт, не трогая TCP и радио.
//
// Полевой краш (раунд 3, живой дамп владельца): сырые
// igmp_leavegroup/igmp_joingroup из loopTask роняли прошивку -
// lwIP этой сборки собран с LWIP_ASSERT_CORE_LOCKED (порт
// lwipopts.h, CONFIG_LWIP_TCPIP_CORE_LOCKING=1): igmp.c требует
// держателя кор-лока, то есть контекст самой tcpip-задачи. На IDF
// 4.4 эталона hexaddon ассерт был выключен и сырой вызов проходил,
// на 3.3.13 давал цикл "подключение -> краш -> ребут". Канонический
// паттерн lwIP для thread-unsafe функций из чужой задачи - перенос
// исполнения в tcpip-задачу: tcpip_try_callback (неблокирующий
// вариант tcpip_callback, объявлен рядом в lwip/tcpip.h) постит
// callback в mbox ядра; переполнение mbox (ERR_MEM) не фатально -
// попытку повторит следующий рефреш (WIFI_MDNS_IGMP_REFRESH_MS) или
// ре-анонс после реконнекта. LOCK_TCPIP_CORE() из loopTask отклонен:
// захват мьютекса ядра в чужой задаче блокирует loop (запрещен
// правилами кода) и ходит вразрез с паттерном порта.
static void mdnsRejoinInTcpip(void* ctx) {
    // Исполняется В tcpip-задаче: ассерт igmp снят контекстом.
    // Смена режима могла убить STA-netif между планированием и
    // исполнением: сверяем указатель с текущим дефолтом (сравнение
    // указателей, не разыменование чужого объекта) и флаг up
    struct netif* n = (struct netif*)ctx;
    if (!n || netif_default != n || !netif_is_up(n)) {
        return;
    }
    ip4_addr_t grp;
    IP4_ADDR(&grp, 224, 0, 0, 251);
    igmp_leavegroup(netif_ip4_addr(n), &grp);  // не член - просто no-op
    igmp_joingroup(netif_ip4_addr(n), &grp);
}

// Планирование ре-ассерта из loopTask: здесь только чтение глобального
// указателя netif_default (не разыменовывается - все обращения к
// объекту в callback, в tcpip-контексте); возврат не анализируется
// вызывающими
static void mdnsRejoin() {
    struct netif* n = netif_default;  // STA - единственный интерфейс с маршрутом
    if (!n) {
        return;
    }
    tcpip_try_callback(mdnsRejoinInTcpip, n);
}

// ----------------------------------------------------------------------------
// Арбитраж радио со сканом веб-морды
// ----------------------------------------------------------------------------

// true, пока скан морды может еще владеть радио (окно от метки старта)
static bool webScanRecent() {
    return webScanMs_ != 0 &&
           (millis() - webScanMs_) < WIFI_SCAN_STALE_MS;
}

// ----------------------------------------------------------------------------
// Directed-фолбэк: скан всех каналов, коннект по BSSID/каналу
// ----------------------------------------------------------------------------

// Скрытые AP не отвечают на broadcast-пробы и прячут SSID в beacon,
// штатный коннект-скан их не находит вовсе (NO_AP_FOUND, хотя сеть
// рядом). После нескольких неудач сканируем сами - все каналы, скрытые
// записи включены - и коннектимся прямо по каналу+BSSID, без
// scan-матчинга. Годятся две записи:
//   1. точное совпадение SSID - AP отвечает на directed-пробу;
//   2. пустой-SSID beacon - роутер (ZyXEL/Keenetic) игнорирует пробы,
//      но beacon-ит с пустым именем; ассоциация несет наш настоящий
//      SSID, AP его валидирует - так подключаются телефоны. Из нескольких
//      скрытых берем сильнейший RSSI; ошибка обрушит ассоциацию и
//      окно повторится позже.
// Попытка АСИНХРОННАЯ: tryDirectedConnect только запускает скан и
// возвращается, directedFinish доводит из следующих проходов update
// (блокирующий скан ~2 с замораживал бы эффекты, кнопку и веб-морду).
static void directedFinish() {
    directedScanning_ = false;
    directedNextMs_ = millis() + WIFI_DIRECTED_RETRY_MS;
    char ssid[SSID_MAX_LEN + 1];
    char pass[WIFI_PASS_MAX_LEN + 1];
    settings::loadWifi(ssid, sizeof(ssid), pass, sizeof(pass));
    const int n = WiFi.scanComplete();
    int named = -1, hiddenRec = -1;
    for (int i = 0; i < n; i++) {
        const String s = WiFi.SSID(i);
        if (s == ssid) {
            if (named < 0 || WiFi.RSSI(i) > WiFi.RSSI(named)) named = i;
        } else if (!s.length()) {
            if (hiddenRec < 0 || WiFi.RSSI(i) > WiFi.RSSI(hiddenRec)) hiddenRec = i;
        }
    }
    const int best = named >= 0 ? named : hiddenRec;
    uint8_t bssid[6] = {0};
    int channel = 0, rssi = 0;
    if (best >= 0) {  // вынуть ДО scanDelete() - он освобождает список
        memcpy(bssid, WiFi.BSSID(best), 6);
        channel = WiFi.channel(best);
        rssi = WiFi.RSSI(best);
    }
    WiFi.scanDelete();
    WiFi.setAutoReconnect(true);
    txApply();
    if (best < 0) {
        // ни совпадения имени, ни скрытых beacon: SSID неверен (он
        // регистрозависим), AP выключен или сеть только 5 ГГц.
        // A6: эталон после этой ветки отдавал радио карусели
        // автореконнекта ядра 2.0.17; в 3.3.13 карусель событийная и
        // молчит (после второй неудачи, причины вне списка
        // реконнекта ядра) - до открытия троттла стояли бы 30 с
        // (WIFI_DIRECTED_RETRY_MS) ноль попыток подключения.
        // Эквивалент механизма эталона на этом ядре: немедленный
        // обычный begin с автореконнектом (как startConnect) и
        // собственным бюджетом - счетчик с нуля, свежие 20 с
        // тишины, иначе старый счетчик мгновенно уводил бы в
        // следующее окно или портал
        Serial.println("[wifi] directed: совпадений нет");
        WiFi.setHostname(MDNS_HOSTNAME);
        WiFi.begin(ssid, pass);
        attemptMs_ = millis();
        failCount_.store(0, std::memory_order_relaxed);
        return;
    }
    Serial.printf("[wifi] directed: %s ch=%d rssi=%d bssid=%02x%02x%02x..%02x%02x%02x\n",
                  named >= 0 ? "имя найдено" : "скрытый beacon",
                  channel, rssi, bssid[0], bssid[1], bssid[2],
                  bssid[3], bssid[4], bssid[5]);
    // hostname обязан ехать в КАЖДЫЙ begin (см. startConnect)
    WiFi.setHostname(MDNS_HOSTNAME);
    WiFi.begin(ssid, pass, channel, bssid);
    attemptMs_ = millis();
    // Неудачи ДО directed уже сожгли бюджет портала (счет >= 10, таймаут
    // давно истек) на наивном пути. Без сброса следующий же проход
    // update убил бы эту ассоциацию в середине хендшейка - directed-
    // попытка получает свой бюджет: счет с нуля, свежие 20 с тишины
    failCount_.store(0, std::memory_order_relaxed);
}

static void directedPoll() {
    if (WiFi.scanComplete() != WIFI_SCAN_RUNNING ||
        millis() - directedScanMs_ > WIFI_DIRECTED_SCAN_MS) {
        directedFinish();
    }
}

// Новые креды сохранены из портала: directed еще сканирует по СТАРЫМ -
// остановить, радио освобождается под новую попытку
static void directedCancel() {
    if (!directedScanning_) {
        return;
    }
    directedScanning_ = false;
    esp_wifi_scan_stop();  // ядро получит SCAN_DONE и освободит бит SCANNING
    WiFi.scanDelete();
    WiFi.setAutoReconnect(true);
}

static void tryDirectedConnect() {
    char ssid[SSID_MAX_LEN + 1];
    char pass[WIFI_PASS_MAX_LEN + 1];
    if (!settings::loadWifi(ssid, sizeof(ssid), pass, sizeof(pass))) {
        return;
    }
    // Радио чужое: скан морды в полете или результат еще не собран.
    // Скан сейчас отскочил бы от бита SCANNING ядра и сжег бы попытку -
    // вернуться на следующем проходе update (троттл не расходуем).
    // Лог одноразовый на серию откладываний (защелка сбрасывается
    // при прохождении гейта, успехе и входе в портал)
    if (WiFi.scanComplete() == WIFI_SCAN_RUNNING || webScanRecent()) {
        if (!directedDeferred_) {
            directedDeferred_ = true;
            Serial.println("[wifi] directed: скан занят, окно отложено");
        }
        return;
    }
    directedDeferred_ = false;
    directedTries_++;  // каждое реальное окно расходует один из цепочки
    Serial.printf("[wifi] directed-скан: \"%s\" (скрытые включены)\n", ssid);
    // сначала остановить карусель автореконнекта: она владеет радио,
    // скан посреди ее попытки просто провалится
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false);
    directedScanMs_ = millis();
    if (WiFi.scanNetworks(true, true, false, WIFI_SCAN_CHAN_MS) ==
        WIFI_SCAN_RUNNING) {
        directedScanning_ = true;
        return;  // directedPoll доведет из следующего прохода update
    }
    // драйвер не взял скан (еще занят после предыдущего): попытка
    // потрачена, как и скан без результата
    directedFinish();
}

// ----------------------------------------------------------------------------
// Попытка STA и портал
// ----------------------------------------------------------------------------

static void enterPortal(const char* reason);

// Обычная попытка STA (первичная или рантайм-реконнект): hostname
// обязан ехать в КАЖДЫЙ begin - роутеры (ZyXEL/Keenetic) регистрируют
// DHCP-имя клиента, реконнект без него теряет запись имя->IP и
// страница перестает открываться по имени до ребута роутера
static void startConnect() {
    char ssid[SSID_MAX_LEN + 1];
    char pass[WIFI_PASS_MAX_LEN + 1];
    if (!settings::loadWifi(ssid, sizeof(ssid), pass, sizeof(pass))) {
        enterPortal("нет сохраненной сети");
        return;
    }
    WiFi.setAutoReconnect(true);  // быстрые ретраи ядра, пока просто хотим подключиться
    WiFi.setHostname(MDNS_HOSTNAME);
    WiFi.begin(ssid, pass);
    // A2: потолок TX применяется здесь, а не только в begin():
    // WiFi.begin синхронно дожидается бита STARTED интерфейса
    // (waitStatusBits в STAClass::begin), в то время как txApply в
    // begin() мог попасть в окно до взведения бита задачей событий -
    // setTxPower гейтится started() и молча не применялся бы
    txApply();
    attemptMs_ = millis();
    setState(State::Connecting, "старт");
    Serial.print("[wifi] подключение к сети: ");
    Serial.println(ssid);
}

// Полный портал: STA выключен целиком. Любая активность STA прыгает по
// каналам и мигает beacon точки - телефоны такую сеть не показывают.
static void enterPortal(const char* reason) {
    if (initialConnect_) {
        // красная вспышка только на провале ПЕРВОГО подключения:
        // ночные ретраи рантайма ленту не зажигают (гейт в startSeq)
        Serial.println("[wifi] подключение не удалось");
        startSeq(CRGB::Red);
    }
    // mDNS НЕ рвать: периодический MDNS.end() + begin() - рулетка
    // mdns_init() после mdns_free(), один проигрыш оставляет резолвер
    // глухим навсегда ("страница мертва по имени, жива по IP"). Стек
    // создается один раз и переживает портал; реконнект мягко
    // ре-анонсирует его (mdns_hostname_set в update)
    s_dns.stop();  // captive DNS прежнего сеанса портала не нужен
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false);
    // имя хоста до смены режима: применяется при старте интерфейсов
    WiFi.setHostname(MDNS_HOSTNAME);
    WiFi.mode(WIFI_AP);
    // Имя точки строится В МОМЕНТ поднятия softAP (порядок startPortal
    // эталона hexaddon: после смены режима, до softAP): <AP_SSID>-
    // <4 hex последних байтов MAC>. Источник - esp_read_mac
    // (ESP_MAC_WIFI_STA, чтение из eFuse). В этом ядре WiFi.macAddress()
    // читает netif STA (NetworkInterface::macAddress) и возвращает нули,
    // когда netif не создан: при чтении в begin() ДО WiFi.mode (как было
    // здесь раньше - давало точку "GTwinkle-0000") и даже сейчас, в
    // AP-only режиме (mode(WIFI_AP) только что освободил STA-netif через
    // STA.onDisable). esp_read_mac не зависит от состояния стека и дает
    // то же значение, которое STA-подключение показывает в морде
    // (базовый MAC платы): SSID несет реальные цифры платы.
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        // отказ теоретически невозможен (чтение eFuse), но буфер без
        // мусора и честный журнал вместо точки со случайным хвостом:
        // деградация - имя без суффикса
        Serial.println("[wifi] MAC не прочитан");
        apSsid_ = String(AP_SSID);
    } else {
        char suffix[5];
        snprintf(suffix, sizeof(suffix), "%02X%02X", mac[4], mac[5]);
        apSsid_ = String(AP_SSID) + "-" + suffix;
    }
    // softAP может молча провалиться сразу после смены режима: ретрай
    // с паузой. Редкий путь, вход в портал разовый - краткая
    // блокировка (до WIFI_AP_RETRIES-1 пауз) против вечного "портал
    // есть, морды в нем нет" (единственное легальное исключение из
    // запрета блокировать loop, см. Правила кода в AGENTS.md)
    apUp_ = false;
    for (uint8_t i = 0; i < WIFI_AP_RETRIES && !apUp_; i++) {
        if (i) {
            delay(WIFI_AP_RETRY_MS);
        }
        apUp_ = WiFi.softAP(apSsid_.c_str(), AP_PASS);
        if (!apUp_) {
            Serial.printf("[wifi] softAP: попытка %u не удалась\n",
                          (unsigned)(i + 1));
        }
    }
    if (apUp_) {
        // нет точки - DNS не на чем отвечать; при отказе портал
        // поднимается без captive-перенаправления - честно в журнал
        if (!s_dns.start(DNS_PORT, "*", WiFi.softAPIP())) {
            Serial.println("[wifi] captive DNS не запущен");
        }
    }
    lastDisc_.store(0, std::memory_order_relaxed);
    failCount_.store(0, std::memory_order_relaxed);
    directedTries_ = 0;  // ретраи из портала начинают цепь окон с нуля
    directedDeferred_ = false;
    portalGraceMs_ = 0;
    attemptMs_ = millis();  // отсчет до первого STA-окна (2 мин)
    setState(State::Portal, reason);
    Serial.printf("[wifi] портал: ssid=%s ip=%s ap=%s\n", apSsid_.c_str(),
                  WiFi.softAPIP().toString().c_str(),
                  apUp_ ? "поднят" : "ОТКАЗ");
    txApply();
}

// STA-окно из портала (после /save или периодический ретрай): портал
// продолжает работать, точка гаснет только после успеха (грейс)
static void portalStaStart() {
    char ssid[SSID_MAX_LEN + 1];
    char pass[WIFI_PASS_MAX_LEN + 1];
    if (!settings::loadWifi(ssid, sizeof(ssid), pass, sizeof(pass))) {
        return;  // без кредов окно нечего пробовать (период молчит)
    }
    WiFi.setAutoReconnect(true);  // ядро само ретраит ассоциацию внутри окна
    WiFi.setHostname(MDNS_HOSTNAME);
    WiFi.mode(WIFI_AP_STA);
    txApply();
    // Бюджет не переносится между окнами: провалы ПРОШЛОГО окна не
    // должны рушить направленным сканом здоровую попытку этого на
    // первых же проходах. Внешняя эскалация (счет >= 10) сюда не
    // смотрит - она живет только вне портала.
    failCount_.store(0, std::memory_order_relaxed);
    WiFi.begin(ssid, pass);
    windowEndMs_ = millis() + WIFI_PORTAL_STA_WINDOW_MS;
    portalGraceMs_ = 0;
    setState(State::PortalSta, "окно STA");
    Serial.printf("[wifi] портал: пробуем STA \"%s\"\n", ssid);
}

// Грейс истек: страница телефона успела опросить /api/state и уйти на
// новый IP - гасим точку, дальше живем как обычный STA
static void closePortalToSta() {
    s_dns.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    txApply();
    portalGraceMs_ = 0;
    setState(State::Online, "портал закрыт, STA подключен");
}

// ----------------------------------------------------------------------------
// Запуск и основной цикл FSM
// ----------------------------------------------------------------------------

void begin() {
    // Креды храним сами в NVS, дублировать их во флеше WiFi-библиотеки
    // не нужно. Сетевой стек поднимаем здесь; сокеты веб-сервера
    // открывает net() строго после этого вызова. Порядок вызовов -
    // как в netBegin эталона (persistent, mode, scanMethod, sleep,
    // потолок TX, подписка на события), без чтений состояния до
    // поднятия стека
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    // Скрытые AP не отвечают на broadcast-пробы и прячут SSID в beacon:
    // дефолтный FAST_SCAN их не находит вовсе (NO_AP_FOUND). ALL_CHANNEL_
    // SCAN проходит все каналы и шлет directed-пробу с нашим SSID,
    // которую скрытый AP ответить обязан. Действует на каждый begin()
    // ниже, включая автореконнект ядра. Стоит ~1-2 с на подключение.
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    // Modem sleep: константа WIFI_MODEM_SLEEP в config.h, дефолт
    // выключен - надежность веб-морды и MQTT важнее экономии нагрева
    WiFi.setSleep(WIFI_MODEM_SLEEP);
    // потолок TX применяется сразу после поднятия стека, до подписки
    // на события (порядок netBegin эталона)
    txApply();
    WiFi.onEvent(onStaConnected, ARDUINO_EVENT_WIFI_STA_CONNECTED);
    WiFi.onEvent(onStaDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    state_ = State::Idle;
    // нет сохраненной сети - startConnect сам откроет портал
    startConnect();
}

void update() {
    const uint32_t now = millis();

    // отложенный старт STA из портала (directed-скан только что
    // остановлен под новые креды - даем драйверу осесть)
    if (staPendingMs_ && (int32_t)(now - staPendingMs_) >= 0) {
        staPendingMs_ = 0;
        portalStaStart();
    }

    // периодический ре-ассерт потолка TX-мощности: стек сбрасывает
    // лимит после смен режимов и рестартов
    if ((now - txCheckMs_) >= WIFI_TX_CHECK_MS) {
        txCheckMs_ = now;
        txApply();
    }

    const bool calibOn = calib::active();

    // Вспышка успеха/ошибки владеет лентой до конца последовательности;
    // на эти ~400 мс FSM на паузе (разовое событие, не цикл ожидания)
    if (seqOn_ && !calibOn) {
        seqRender();
        return;
    }

    const bool conn = (WiFi.status() == WL_CONNECTED);

    // Heartbeat: живой захват зависших состояний и утечек heap (даже
    // Online может быть "страница мертва" - по непрерывным hb это видно)
    static uint32_t hbMs = 0;
    if ((int32_t)(now - hbMs) >= 0) {
        hbMs = now + WIFI_HEARTBEAT_MS;
        Serial.printf("[wifi] hb: %s ip=%s heap=%u\n", stateName(state_),
                      ipText().c_str(), (unsigned)ESP.getFreeHeap());
    }

    if (conn) {
        // ---- общая часть живого STA (в любом состоянии) ----
        // устаревшая причина не должна всплывать после успеха; новый
        // обрыв начнет цепь directed-окон заново
        lastDisc_.store(0, std::memory_order_relaxed);
        failCount_.store(0, std::memory_order_relaxed);
        directedTries_ = 0;
        directedDeferred_ = false;  // успех закрыл серию откладываний
        if (directedScanning_) {
            directedCancel();  // подключились и так: скан не нужен
        }

        // DHCP может выдать ДРУГОЙ адрес после реконнекта - тихая смена
        // IP неотличима от "страница мертва" для того, кто ходит по
        // старому адресу
        static IPAddress lastIp;
        if (WiFi.localIP() != lastIp) {
            lastIp = WiFi.localIP();
            Serial.printf("[wifi] IP: %s\n", lastIp.toString().c_str());
        }

        // Реконнект при живом стеке: НЕ рвать/пересоздавать - повторная
        // установка того же имени перезапускает цикл probe+announce и
        // ставит свежую A-запись с ТЕКУЩИМ IP (клиентские кэши лечатся,
        // обновленный DHCP-лизон покрыт). prevConn_ взводится только
        // здесь и сбрасывается на каждом проходе без сети - срабатывает
        // один раз на РЕКОННЕКТ. NB: вызов начинается с goodbye (TTL 0)
        // - короткое окно "имени нет" на каждый реконнект, осознанный
        // размен.
        if (!prevConn_ && mdnsUp_) {
            if (mdns_hostname_set(MDNS_HOSTNAME) == ESP_OK) {
                Serial.println("[wifi] mDNS: ре-анонс после реконнекта");
            } else {
                Serial.println("[wifi] mDNS: ре-анонс не удался");
            }
        }
        prevConn_ = true;

        if (!mdnsUp_) {
            // тихий отказ запуска - это и есть "мертво по имени, живо по
            // IP": ретрай с журналом (конфликт имени или заклинивший
            // после многих рестартов стек)
            static uint32_t mdnsRetryMs = 0;
            if ((int32_t)(now - mdnsRetryMs) >= 0) {
                if (MDNS.begin(MDNS_HOSTNAME)) {
                    MDNS.addService("http", "tcp", WEB_PORT);
                    mdnsUp_ = true;
                    mdnsRejoin();  // lwip "помнит" группу: свежего
                                   // IGMP-репорта не вышло бы - выпускаем
                    Serial.print("[wifi] mDNS: http://");
                    Serial.print(MDNS_HOSTNAME);
                    Serial.println(".local");
                } else {
                    mdnsRetryMs = now + WIFI_MDNS_RETRY_MS;
                    Serial.println("[wifi] mDNS: запуск не удался, ретрай позже");
                }
            }
        } else {
            // Профилактика при стабильном линке: обновлять IGMP-членство
            // самим (стабильность и морит таблицу snooping роутера)
            static uint32_t rejoinMs = 0;
            if ((int32_t)(now - rejoinMs) >= 0) {
                rejoinMs = now + WIFI_MDNS_IGMP_REFRESH_MS;
                mdnsRejoin();
            }
        }
    } else {
        // защелка ре-анонса: взводится на каждом проходе без сети
        prevConn_ = false;
    }

    switch (state_) {
        case State::Connecting: {
            if (conn) {
                s_dns.stop();  // портальный DNS не нужен
                setState(State::Online, "подключено");
                startSeq(CRGB::Green);
                break;
            }
            // directed владеет радио, пока скан идет: ретраи и портал
            // обязаны ждать - "20 с тишины" открыли бы портал поверх
            // попытки, которая еще и не начиналась
            if (directedScanning_) {
                directedPoll();
                break;
            }
            // Эскалация. Оба числа пишутся из WiFi EVENT task: читаем по
            // разу за проход, одно решение не смешивает два момента
            const uint8_t fails = failCount_.load(std::memory_order_relaxed);
            const uint8_t disc = lastDisc_.load(std::memory_order_relaxed);
            const bool environmental = reasonEnvironmental(disc);
            const bool credential = reasonCredential(disc);
            // первичное подключение - удвоенный порог портала: бут-флэк
            // среды (роутер грузится дольше старта гирлянды) не должен
            // открывать портал мгновенно
            const uint8_t portalAt =
                initialConnect_ ? WIFI_FAIL_PORTAL_FIRST : WIFI_FAIL_PORTAL;
            if (fails >= WIFI_FAIL_DIRECTED && !credential &&
                (int32_t)(now - directedNextMs_) >= 0) {
                // скрытый AP / упрямый NO_AP_FOUND: проба по точному
                // SSID и коннект по BSSID прежде, чем сдаваться.
                // Кредитные причины сюда не ходят: неверный пароль
                // сканом не лечится
                tryDirectedConnect();
            } else if (((now - attemptMs_) > WIFI_STA_TIMEOUT_MS ||
                         fails >= portalAt) &&
                       !(environmental &&
                         directedTries_ < WIFI_DIRECTED_MAX_TRIES)) {
                // порог отвергнутых попыток или 20 с тишины -> полный
                // портал (только AP): beacon стабилен, телефоны точку
                // видят всегда. Средовая причина держит портал до
                // израсходованной цепочки directed-окон (~90 с борьбы);
                // кредитная (неверный пароль) идет сюда без цепочки
                enterPortal(disc
                                ? WiFi.disconnectReasonName((wifi_err_reason_t)disc)
                                : "таймаут попытки");
            }
            break;
        }
        case State::Online:
            if (!conn) {
                // причина уже в журнале (событие разрыва выше); здесь
                // loopTask только увидел статус. Метка попытки - с
                // момента потери: авто-реконнект ядра крутится сам
                setState(State::Connecting, "потеря сети");
                initialConnect_ = false;
                attemptMs_ = now;
            }
            break;
        case State::Portal:
            s_dns.processNextRequest();
            // Скан морды молча втыкает AP_STA (scanNetworks ядра
            // включает STA на каждый скан): после скана гасим STA
            // обратно - beacon точки обязан быть стабильным, ретраи
            // включает только окно ниже. Оба гейта нужны: бит SCANNING
            // ядра врет (см. webScanRecent), окно занятости честнее
            if (WiFi.getMode() == WIFI_AP_STA &&
                WiFi.scanComplete() != WIFI_SCAN_RUNNING &&
                !webScanRecent()) {
                WiFi.mode(WIFI_AP);
                txApply();
            }
            // раз в 2 мин короткое окно STA: оживание после ребута
            // роутера без человека (точка мигает эти 15 с - цена)
            if ((now - attemptMs_) > WIFI_PORTAL_STA_PERIOD_MS) {
                attemptMs_ = now;
                Serial.println("[wifi] портал: периодическое окно STA");
                portalStaStart();
            }
            break;
        case State::PortalSta: {
            if (conn) {
                if (!portalGraceMs_) {
                    // грейс: страница телефона (все еще на точке)
                    // успевает опросить /api/state, узнать STA-IP и
                    // уйти за устройством
                    portalGraceMs_ = now + WIFI_PORTAL_GRACE_MS;
                    Serial.printf(
                        "[wifi] портал: STA поднялся, точка закроется через %u с\n",
                        (unsigned)(WIFI_PORTAL_GRACE_MS / 1000));
                    startSeq(CRGB::Green);
                } else if ((int32_t)(now - portalGraceMs_) >= 0) {
                    closePortalToSta();
                }
                break;
            }
            // STA упал посреди грейса: точка остается, окно продолжает бой
            portalGraceMs_ = 0;
            if (directedScanning_) {
                directedPoll();
                break;
            }
            const uint8_t fails = failCount_.load(std::memory_order_relaxed);
            // кредитные причины не ходят в directed и внутри окна
            // портала: неверный пароль окно не спасет
            const bool credential =
                reasonCredential(lastDisc_.load(std::memory_order_relaxed));
            if (fails >= WIFI_FAIL_DIRECTED && !credential &&
                (int32_t)(now - directedNextMs_) >= 0) {
                // тот же directed-фолбэк, и он реально идет ВНУТРИ окна:
                // ядро автореконнектит, счет доходит до 3 в самом окне.
                // Скан ест ~2 с окна - продлеваем
                tryDirectedConnect();
                windowEndMs_ = now + WIFI_PORTAL_STA_WINDOW_MS;
            } else if ((int32_t)(now - windowEndMs_) >= 0) {
                // короткая попытка не удалась: гасим STA, точка снова
                // стабильна; автореконнект выключаем - ретраи только
                // внутри окон
                WiFi.setAutoReconnect(false);
                WiFi.disconnect(false);
                WiFi.mode(WIFI_AP);
                txApply();
                setState(State::Portal, "окно STA закрыто");
            }
            break;
        }
        default:
            break;
    }

    // Индикация лентой: желтое - подключение, синее - портал (окно
    // индикации одно на весь портал, см. setState)
    if (!calibOn && indicateActive(now)) {
        if (state_ == State::Connecting) {
            faderRender(CRGB::Yellow);
        } else {
            faderRender(CRGB::Blue);
        }
    }
}

// ----------------------------------------------------------------------------
// Публичный API
// ----------------------------------------------------------------------------

bool ledsBusy() {
    return seqOn_ || indicateActive(millis());
}

bool isOnline() {
    // грейс портала тоже онлайн: MQTT может начинать соединение, не
    // дожидаясь гашения точки
    const bool grace = (state_ == State::PortalSta) && portalGraceMs_;
    return (state_ == State::Online || grace) &&
           WiFi.status() == WL_CONNECTED;
}

// true, пока открыт портал (точка доступа): handleSave по нему решает,
// подключаться живьем вместо перезагрузки
bool inPortal() {
    return state_ == State::Portal || state_ == State::PortalSta;
}

// Идет ли directed-скан FSM: /scan веб-морды по нему честно отвечает
// занятостью, не пытаясь стартовать второй скан поверх
bool directedScanning() {
    return directedScanning_;
}

// Метка старта скана веб-морды (вызывает net.cpp из /scan):
// directed-фолбэк не стартует поверх - радио одно на всех
void noteWebScan() {
    webScanMs_ = millis();
}

// Сохранение кредов из портала (POST /save): живая попытка БЕЗ ребута.
// Точка остается и гаснет через WIFI_PORTAL_GRACE_MS после успеха -
// страница телефона успевает опросить состояние и уйти на новый IP.
// Вне портала - пустая операция (ребут делает вызывающий).
void portalTrySta() {
    if (state_ != State::Portal && state_ != State::PortalSta) {
        return;
    }
    if (directedScanning_) {
        // фолбэк сканирует по СТАРЫМ кредам: остановить, новая попытка
        // стартует из update, когда стоп осядет в драйвере
        directedCancel();
        staPendingMs_ = millis() + WIFI_STA_PENDING_MS;
        Serial.println("[wifi] портал: directed-скан остановлен под новые креды");
        return;
    }
    portalStaStart();
}

String ipText() {
    if (WiFi.status() == WL_CONNECTED) {
        return WiFi.localIP().toString();
    }
    if (state_ == State::Portal || state_ == State::PortalSta) {
        return WiFi.softAPIP().toString();
    }
    return String("");
}

// Имя сети для веб-морды: активное подключение или сохраненное
String ssidText() {
    if (WiFi.status() == WL_CONNECTED) {
        return WiFi.SSID();
    }
    char ssid[SSID_MAX_LEN + 1];
    char pass[WIFI_PASS_MAX_LEN + 1];
    if (settings::loadWifi(ssid, sizeof(ssid), pass, sizeof(pass))) {
        return String(ssid);
    }
    return String("");
}

}  // namespace wifi
