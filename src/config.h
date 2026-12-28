#pragma once

#include <Arduino.h>
#include <FastLED.h>
#include <stdint.h>

// ============================================================================
// Тут единый источник всех параметров прошивки gyvertwink.
// Правьте значения только здесь. В модулях магических чисел нет.
// ============================================================================

// ------------------------- Прошивка -----------------------------------------

constexpr const char* FW_VERSION = "2.1.1";

// ------------------------- Ядро ----------------------------------------------

// Частота CPU, МГц (применяется setCpuFrequencyMhz в начале setup).
// 160 - максимум ESP32-C3. Снизьте до 80, если корпус заметно греется:
// температура кристалла видна в веб-морде (Настройки, карточка Лента,
// строка "ЦП:") и в MQTT (sensor temp). На 80 МГц Perlin-шум на большом
// ledAm может не успевать в кадр 30 мс - следите за плавностью.
constexpr uint8_t CPU_FREQ_MHZ = 160;

// ------------------------- Пины ESP32-C3 ------------------------------------

// Данные ленты WS2812. GPIO3 - свободный обычный пин (не strap, не flash).
constexpr uint8_t LED_PIN = 3;

// Кнопка: один контакт на пин, второй на GND, подтяжка внутренняя
// (INPUT_PULLUP), активный уровень - низкий. GPIO9 - strap-пин ESP32-C3:
// зажатая в момент подачи питания кнопка уводит чип в режим загрузчика.
constexpr uint8_t BTN_PIN = 9;

// Порядок цветовых каналов диодов (GRB - типовой для WS2812)
constexpr EOrder LED_COLOR_ORDER = GRB;

// Цветокоррекция FastLED для типовой ленты WS2812
constexpr CRGB LED_COLOR_CORRECTION = TypicalLEDStrip;

// ------------------------- Лента ---------------------------------------------

// Максимальное число диодов (размер буфера leds и карты xy)
constexpr uint16_t LED_MAX = 500;

// Дефолтное число диодов
constexpr uint16_t DEFAULT_LED_AM = 198;

// ------------------------- Дефолты общих настроек (Cfg оригинала) -----------

constexpr bool DEFAULT_POWER = true;        // питание после старта
constexpr uint8_t DEFAULT_BRIGHT = 100;     // яркость 0-255
constexpr bool DEFAULT_AUTO_CH = false;      // автосмена эффектов
constexpr bool DEFAULT_RND_CH = false;       // случайный порядок смены
constexpr uint16_t DEFAULT_PRD_CH = 1;      // период смены, минуты
constexpr uint16_t DEFAULT_OFF_TMR = 60;    // таймер сна, минуты

// Лимит периодов (автосмена и сон), минуты. 1440 - сутки, совпадает с max
// в HA discovery; валидация веб-морды и MQTT отбрасывает все вне 1..1440
constexpr uint16_t PERIOD_MAX_MINUTES = 1440;

// ------------------------- Эффекты ------------------------------------------

// 11 палитр x 2 варианта: 0-10 - диагональный градиент по калибровочной
// карте, 11-21 - Perlin noise. Порядок палитр как в palettes.h оригинала.
constexpr uint8_t ACTIVE_PALETTES = 11;
constexpr uint8_t EFFECT_COUNT = ACTIVE_PALETTES * 2;

// Дефолты одного эффекта (как в оригинале)
constexpr bool DEFAULT_FAV = true;
constexpr uint8_t DEFAULT_SCALE = 50;
constexpr uint8_t DEFAULT_SPEED = 150;

// Период кадра эффектов, мс (как в оригинале)
constexpr uint8_t FRAME_MS = 30;
// Плавная смена эффекта: 25 кадров через blend(..., 40)
constexpr uint8_t FADE_FRAMES = 25;
constexpr uint8_t FADE_BLEND = 40;

// Имена эффектов для веб-морды. Индекс массива обязан совпадать
// с номером эффекта (палитры в порядке palettes.h).
const char* const EFF_NAMES[EFFECT_COUNT] = {
    "PartyColors Grad",   "RainbowColors Grad",   "RainbowStripe Grad",
    "Sunset_Real Grad",   "dkbluered Grad",       "warmGrad Grad",
    "coldGrad Grad",      "hotGrad Grad",         "pinkGrad Grad",
    "cyperpunk Grad",     "redwhite Grad",
    "PartyColors Noise",  "RainbowColors Noise",  "RainbowStripe Noise",
    "Sunset_Real Noise",  "dkbluered Noise",      "warmGrad Noise",
    "coldGrad Noise",     "hotGrad Noise",        "pinkGrad Noise",
    "cyperpunk Noise",    "redwhite Noise",
};

// ------------------------- Кнопка -------------------------------------------

constexpr uint32_t BTN_DEBOUNCE_MS = 30;    // дебаунс
constexpr uint32_t BTN_HOLD_MS = 400;       // порог удержания (дальше - яркость)
constexpr uint32_t BTN_STEP_MS = 300;       // шаг яркости при удержании
constexpr uint32_t BTN_CLICK_GAP_MS = 400;  // окно ожидания следующего клика
constexpr int8_t BTN_BRIGHT_STEP = 30;      // шаг яркости за удержание
constexpr uint32_t BTN_BEGIN_SETTLE_MS = 5; // пауза после настройки пина в setup

// ------------------------- Сеть и веб-морда --------------------------------

// Имя mDNS: страница доступна как http://gtwinkle.local
// Жесткая связь: CN и SAN сертификата калибровки собираются из этого
// имени в calib.cpp ("<MDNS_HOSTNAME>.local" + "<MDNS_HOSTNAME>"), серт
// всегда покрывает фактическое mDNS-имя страницы. При смене имени
// поднимите CERT_BLOB_VER - серт со старым SAN перегенерируется.
constexpr const char* MDNS_HOSTNAME = "gtwinkle";

// Порт веб-морды
constexpr uint16_t WEB_PORT = 80;

// Точка доступа при отсутствии/недоступности сохраненной сети
constexpr const char* AP_SSID = "GTwinkle";
// ВНИМАНИЕ: поменяйте пароль точки доступа перед эксплуатацией!
constexpr const char* AP_PASS = "12345678";

// Modem sleep WiFi: true - радио гаснет между beacon-окнами (чип
// холоднее), ценой всплесков задержки 100-300 мс и потерь пакетов на
// части роутеров и телефонов (веб-морда "подвисает", MQTT рвется).
// ДЕФОЛТ false - надежность связи важнее экономии нагрева. Включайте
// true только если нагрев беспокоит сильнее отзывчивости; окно
// OTA-аплоада (net.cpp, POST /update) всегда гасит сон на время
// передачи независимо от этой константы.
constexpr bool WIFI_MODEM_SLEEP = false;

// Таймаут тишины ОДНОЙ STA-попытки, мс: нет ни события разрыва, ни
// подключения (авто-реконнект ядра молчит) - попытка считается
// проваленной, FSM эскалирует (directed-окно или портал). Источник
// решения - событие разрыва ядра (причина + счетчик), этот таймаут -
// только страховка от зависаний без событий.
constexpr uint32_t WIFI_STA_TIMEOUT_MS = 20000;

// Счет отвергнутых подряд STA-попыток (события разрыва ядра), при
// котором запускается directed-скан (окно борьбы за сеть до портала)
constexpr uint8_t WIFI_FAIL_DIRECTED = 3;

// Счет отвергнутых подряд STA-попыток (события разрыва ядра), при
// котором открывается портал, если причина не держит его directed-
// окнами (см. классификацию причин в wifimgr.cpp)
constexpr uint8_t WIFI_FAIL_PORTAL = 10;

// Тот же порог на ПЕРВИЧНОМ подключении после старта: бут-флэк среды
// (роутер грузится дольше старта гирлянды, провод еще не воткнут) не
// должен открывать портал мгновенно - вдвое больше борьбы
constexpr uint8_t WIFI_FAIL_PORTAL_FIRST = 20;

// Directed-фолбэк: сколько окон (скан всех каналов + коннект по
// BSSID/каналу) борется за сеть, прежде чем портал может выиграть.
// Средовые причины (BEACON_TIMEOUT/AUTH_EXPIRE - роутер ушел,
// NO_AP_FOUND - неверный SSID или 5 ГГц, ASSOC_EXPIRE - ассоциация
// протухла) - ~90 с борьбы; кредитные (4WAY_HANDSHAKE_TIMEOUT и
// AUTH_FAIL - неверный пароль, MIC_FAILURE и IE_IN_4WAY_DIFFERS -
// битый хендшейк) НИКОГДА не ходят в directed - портал с первой
// эскалации.
constexpr uint8_t WIFI_DIRECTED_MAX_TRIES = 3;

// Троттл между directed-окнами, мс: окно не чаще, чем раз в 30 с
constexpr uint32_t WIFI_DIRECTED_RETRY_MS = 30000;

// Страховка зависшего directed-скана, мс (ядро само репортит отказ
// скана после max_ms_per_chan * 20, это - потолок ожидания)
constexpr uint32_t WIFI_DIRECTED_SCAN_MS = 3000;

// Время пребывания на одном канале при скане, мс: 120 - компромисс
// скорости (весь 2.4 ГГц ~2 с) и слышимости. Единый dwell и для
// directed-скана wifimgr, и для /scan веб-морды.
constexpr uint32_t WIFI_SCAN_CHAN_MS = 120;

// Окно занятости радио после старта скана веб-морды, мс. На биты ядра
// полагаться нельзя: бит SCANNING живет в ядре 3.3.13 до 60 с (свой
// внутренний таймаут), а морда сбрасывает его сама на ~12 с
// (WIFI_SCAN_TIMEOUT_MS в net.cpp) - оба не говорят, когда драйвер
// РЕАЛЬНО отпустил радио. Directed-фолбэк ориентируется на это окно
// от метки старта скана (noteWebScan).
constexpr uint32_t WIFI_SCAN_STALE_MS = 30000;

// Портал: период автоматических STA-окон (оживание после ребута
// роутера без человека), мс
constexpr uint32_t WIFI_PORTAL_STA_PERIOD_MS = 120000;

// Портал: длительность одного STA-окна, мс (точка мигает эти секунды -
// цена окна)
constexpr uint32_t WIFI_PORTAL_STA_WINDOW_MS = 15000;

// Портал: сколько секунд точка живет после успеха STA, мс - страница
// телефона (все еще на точке) успевает опросить /api/state, узнать
// новый IP и перейти за устройством (Android <имя>.local не резолвит)
constexpr uint32_t WIFI_PORTAL_GRACE_MS = 6000;

// Период heartbeat-строки WiFi в Serial (состояние, IP, heap), мс:
// живой захват зависших состояний и утечек heap
constexpr uint32_t WIFI_HEARTBEAT_MS = 30000;

// Ретраи запуска softAP при входе в портал и пауза между ними: softAP
// может молча провалиться сразу после смены режима. Пауза - единственное
// легальное bounded-блокирование loop (см. Правила кода в AGENTS.md):
// редкий разовый путь, до WIFI_AP_RETRIES-1 пауз.
constexpr uint8_t WIFI_AP_RETRIES = 3;
constexpr uint32_t WIFI_AP_RETRY_MS = 100;

// Пауза перед STA-попыткой после остановки directed-скана под новые
// креды из портала: драйверу нужно осесть, мс
constexpr uint32_t WIFI_STA_PENDING_MS = 50;

// Пауза между ретраями запуска mDNS при живом подключении, мс: тихий
// отказ запуска - это "мертво по имени, живо по IP", ретрай с журналом
constexpr uint32_t WIFI_MDNS_RETRY_MS = 5000;

// Период ре-ассерта IGMP-членства группы mDNS 224.0.0.251 при живом
// подключении, мс: роутеры с IGMP snooping забывают порт без
// membership-репортов и перестают доставлять входящий мультикаст
// (".local мертв, IP жив"). Пара UDP-пакетов, TCP и линк не трогает.
constexpr uint32_t WIFI_MDNS_IGMP_REFRESH_MS = 180000;

// Окно статусной индикации лентой в режимах подключения/портала, мс: по
// истечении лента отдается эффектам (без роутера гирлянда обязана
// работать). При выключенном питании индикация не рисуется вовсе.
// Каждое новое состояние (попытка подключения, вход в портал) запускает
// окно заново.
constexpr uint32_t WIFI_INDICATE_MS = 30000;

// Порт DNS captive portal (точка доступа): wildcard-ответы на любые имена
// ведут на страницу настроек, всплывает окно входа у телефона
constexpr uint16_t DNS_PORT = 53;

// Мощность передатчика WiFi, dBm. 19.5 - полная мощность чипа; снижать при
// помехах или расстроенной антенне платы. Маппинг на дискретные уровни
// wifi_power_t - в wifimgr.cpp (txPowerLevel). Сейчас 19.5 - откатываемый
// эксперимент против нестабильного подключения при слабом аплинке
// (полевые баги раунда 1): если не поможет или чип заметно греется -
// верните 11 и перешейте.
constexpr float WIFI_TX_POWER_DBM = 19.5f;

// Период ре-ассерта потолка мощности TX из update, мс: WiFi-стек имеет
// привычку сбрасывать лимит после смен режимов и рестартов
constexpr uint32_t WIFI_TX_CHECK_MS = 5000;

// Задержка перезагрузки после сохранения WiFi из веб-морды, мс
constexpr uint32_t WEB_SAVE_REBOOT_DELAY_MS = 2000;

// Максимальное число сетей в результате скана для веб-морды
constexpr uint8_t WIFI_SCAN_MAX_NETWORKS = 24;

// Таймаут асинхронного скана сетей, мс
constexpr uint32_t WIFI_SCAN_TIMEOUT_MS = 12000;

// Порог одной колонки грида эффектов веб-морды, px: на экранах уже
// порога карточки идут в одну колонку. Единый источник для CSS
// media-запроса и JS matchMedia в net.cpp.
constexpr uint16_t GRID_1COL_MAX = 359;

// Порог сброса накопленного куска главной страницы в клиент (отдача
// chunked по мере сборки): пик heap равен размеру одного куска, а не
// всей страницы
constexpr uint16_t WEB_PAGE_CHUNK = 8192;

// Максимальная длина числового аргумента API-запроса, цифры
// (порт 65535 - 5 цифр)
constexpr uint8_t WEB_ARG_MAX_DIGITS = 5;

// Лимиты полей настроек (веб-морда и NVS)
constexpr uint8_t SSID_MAX_LEN = 32;
constexpr uint8_t WIFI_PASS_MAX_LEN = 64;
constexpr uint8_t MQTT_HOST_LEN = 64;
constexpr uint8_t MQTT_USER_LEN = 32;
constexpr uint8_t MQTT_PASS_LEN = 64;

// Дефолты MQTT-брокера (хранятся в NVS, применяются на следующем этапе)
constexpr uint16_t MQTT_PORT_DEFAULT = 1883;

// Префикс топиков MQTT. Фактическая база в рантайме - <MQTT_BASE>-<3
// младших байта MAC> (собирается в Mqtt::begin): у двух гирлянд на одном
// брокере раздельные дерево топиков и uniq_id/dev.ids в HA discovery,
// команды не выполняются обеими. Имя mDNS НЕ меняется. Топики:
// <base>/avail, <base>/<параметр>/state, <base>/<параметр>/set
constexpr const char* MQTT_BASE = "gyvertwink";

// Период перепубликации состояния, с: защита от потерянных сообщений
constexpr uint16_t MQTT_HEARTBEAT_S = 30;

// Температура кристалла (сенсор C3) в MQTT: опрос в такт heartbeat
// (те же 30 с), публикация при дельте >= MQTT_TEMP_DELTA_C от последней
// отправленной или раз в MQTT_TEMP_FORCE_S принудительно. Клики
// управления температуру не публикуют: механика живет только в
// heartbeat-ветке update, publishAll ее не трогает
constexpr float MQTT_TEMP_DELTA_C = 1.0f;
constexpr uint16_t MQTT_TEMP_FORCE_S = 60;

// Бэкофф реконнекта: старт и потолок, мс. Удвоение на каждую неудачную
// попытку, сброс к старту при успешном подключении.
constexpr uint32_t MQTT_RETRY_MS = 5000;
constexpr uint32_t MQTT_RETRY_MAX_MS = 60000;

// Дедлайн закрытия живой сессии при смене брокера из веб-морды, мс:
// после него новые настройки применяются принудительно, даже если
// библиотека не закрыла соединение сама
constexpr uint32_t MQTT_BROKER_CLOSE_DEADLINE_MS = 5000;

// Буферы MQTT: payload команды (имя эффекта до 25 символов + запас),
// топик состояния/команды, топик discovery-конфига
constexpr uint8_t MQTT_PAYLOAD_MAX = 32;
constexpr uint8_t MQTT_TOPIC_MAX = 48;
constexpr uint8_t MQTT_DISC_TOPIC_MAX = 80;

// Буферы discovery: строка options селекта эффектов, ее обрамление
// (",\"options\":[...]"), ключи min/max number-сущностей и блоб одной
// discovery-записи
constexpr uint16_t MQTT_OPTIONS_MAX = 768;
constexpr uint16_t MQTT_OPTIONS_EXTRA_MAX = 800;
constexpr uint16_t MQTT_DISC_EXTRA_MAX = 48;
constexpr uint16_t MQTT_DISCOVERY_MAX = 960;

// ------------------------- Калибровка (HTTPS :443) -------------------------

// Порт HTTPS-сервера калибровки. В core 3.3.13 TLS-сервера нет (только
// клиент NetworkClientSecure), сервер поднят напрямую на публичном API
// mbedtls поверх BSD-сокетов lwIP.
constexpr uint16_t CALIB_PORT = 443;

// Backlog слушающего сокета: калибровка держит одну TLS-сессию, но
// браузеры открывают параллельные соединения (keep-alive + новое), и
// очередь SYN обязана их переживать; лишние принимаются и закрываются
// без хендшейка.
constexpr int CALIB_BACKLOG = 4;

// Яркость калибровочного диода (как в parsing.ino оригинала: show 200)
constexpr uint8_t CALIB_LED_BRIGHT = 200;

// Буферы минимального HTTP-разбора поверх TLS (только один клиент).
// CALIB_READ_CHUNK - порция за один mbedtls_ssl_read в loopTask
// (статический буфер, не на стеке).
constexpr uint16_t CALIB_READ_CHUNK = 512;
constexpr uint16_t CALIB_HEAD_MAX = 1024;
constexpr uint16_t CALIB_BODY_MAX = 8192;   // finish: до 500 пар координат

// Буфер статусной строки ответа страницы калибровки (статус,
// Content-Type, Content-Length, Connection)
constexpr uint16_t CALIB_PAGE_HEAD_MAX = 128;

// Таймаут TLS-хендшейка и простоя keep-alive соединения, мс
constexpr uint32_t CALIB_HANDSHAKE_TIMEOUT_MS = 10000;
constexpr uint32_t CALIB_HTTP_IDLE_TIMEOUT_MS = 15000;

// Таймаут режима калибровки без запросов, мс: закрытая/убитая вкладка не
// держит эффекты на паузе до ребута - режим выключается штатно
constexpr uint32_t CALIB_IDLE_TIMEOUT_MS = 120000;

// Лимиты DER-блобов сертификата и ключа в NVS (ECDSA P-256: серт до 1 КБ,
// ключ до 0.5 КБ)
constexpr uint16_t CERT_DER_MAX = 1024;
constexpr uint16_t KEY_DER_MAX = 512;

// Буферы имени сертификата: fqdn "<MDNS_HOSTNAME>.local" и subject
// "CN=<fqdn>" (собираются в generateCert)
constexpr uint16_t CERT_FQDN_MAX = 48;
constexpr uint16_t CERT_SUBJECT_MAX = 56;

// Запас рабочих буферов генерации серта/ключа сверх размера блоба NVS:
// mbedtls пишет DER в КОНЕЦ буфера
constexpr uint16_t DER_WORK_MARGIN = 128;

// Версия блоба сертификата в NVS (ключ "tlsver"). v1: серт без SAN/SKI/AKI
// и с непроверенными возвратами x509write_crt_set_* (битая validity).
// v2: serial по RFC 5280 (A2), validity "YYYYMMDDhhmmss" без Z (A3),
// SAN + SKI + AKI + basicConstraints (A4). v3: SAN и CN по MDNS_HOSTNAME
// (gtwinkle.local; раньше gyvertwink.local, который mDNS не рекламировал)
// и keyUsage/extendedKeyUsage. Несовпадение версии - перегенерация
// при старте.
constexpr uint8_t CERT_BLOB_VER = 3;

// CN subject/issuer и DNS-имена SAN не хранятся литералами: calib.cpp
// собирает их из MDNS_HOSTNAME ("CN=<MDNS_HOSTNAME>.local", SAN DNS
// "<MDNS_HOSTNAME>.local" + "<MDNS_HOSTNAME>"). Литералы врозь с
// MDNS_HOSTNAME приводили к серту с именем, которого никто не резолвит.

// SAN: IP точки доступа (192.168.4.1 - дефолт softAP)
constexpr uint8_t CERT_SAN_IP[4] = {192, 168, 4, 1};

// Валидность серта: формат mbedtls 3.6.7 "YYYYMMDDhhmmss" - ровно 14
// символов, БЕЗ суффикса Z (mbedtls_x509write_crt_set_validity отвергает
// любую другую длину, Z дописывает сам writer). 2024-2054: старт в
// прошлом, у устройства нет RTC до NTP, серт обязан быть валиден сразу
// после включения.
constexpr const char* CERT_NOT_BEFORE = "20240101000000";
constexpr const char* CERT_NOT_AFTER = "20540101000000";

// ------------------------- OTA ----------------------------------------------

// Задержка перезагрузки после успешного веб-аплоада прошивки, мс:
// ответ /update успевает уйти клиенту, MQTT видит isRestartPending
// и закрывает соединение до рестарта
constexpr uint32_t OTA_REBOOT_DELAY_MS = 2000;

// ------------------------- Хранилище ----------------------------------------

// Namespace NVS (Preferences)
constexpr const char* NVS_NAMESPACE = "gtwink";

// Версия схемы данных в NVS: при несовпадении или первом старте
// настройки эффектов и общие настройки сбрасываются к дефолтам оригинала.
// v3: prdCh/offTmr расширены с uint8_t до uint16_t (1-1440).
constexpr uint8_t SCHEMA_VER = 3;
