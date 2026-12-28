#include "net.h"

#include <Update.h>
#include <WiFi.h>

#include "esp_heap_caps.h"

#include "calib.h"
#include "effects.h"
#include "mqtt.h"
#include "settings.h"
#include "state.h"
#include "switcher.h"
#include "wifimgr.h"

// Флаг режима записи образа (extern в state.h, читает main.cpp): идет
// веб-аплоад POST /update. Пока true, main.cpp не рисует эффекты:
// запись Update.write на время гасит flash-кэш, рендер ленты в этот
// момент - риск крэша. Снимается только по ошибке/обрыву; при успехе
// держится до перезагрузки (лента остается черной).
bool otaActive = false;

// ----------------------------------------------------------------------------
// Вспомогательные функции (экранирование, валидация, тексты)
// ----------------------------------------------------------------------------

namespace {

// Экранирование текста для вставки в HTML (SSID чужих сетей может содержать
// разметку и скрипты - защита от XSS через чужую точку)
String escapeHtml(const String& in) {
    String out;
    out.reserve(in.length() + 16);
    for (size_t i = 0; i < in.length(); ++i) {
        const char c = in.charAt(i);
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c; break;
        }
    }
    return out;
}

// Экранирование строки для JSON (кавычки, обратный слэш; управляющие
// символы выбрасываются - в SSID они не отображаются)
String escapeJson(const String& in) {
    String out;
    out.reserve(in.length() + 8);
    for (size_t i = 0; i < in.length(); ++i) {
        const char c = in.charAt(i);
        if (c == '"') {
            out += "\\\"";
        } else if (c == '\\') {
            out += "\\\\";
        } else if ((unsigned char)c >= 0x20) {
            out += c;
        }
    }
    return out;
}

// Извлечение нормализованного хоста из URL заголовков Origin/Referer:
// "http://host:port/path" -> "host", в нижнем регистре
String hostFromUrl(const String& url) {
    const int schemeEnd = url.indexOf("://");
    if (schemeEnd < 0) {
        return "";
    }
    String host = url.substring(schemeEnd + 3);
    for (size_t i = 0; i < host.length(); ++i) {
        const char c = host.charAt(i);
        if (c == '/' || c == ':' || c == '?' || c == '#') {
            host = host.substring(0, i);
            break;
        }
    }
    host.toLowerCase();
    return host;
}

// Применение питания (кнопки Вкл/Выкл, POST /api/power)
void applyPower(bool v) {
    cfg.power = v;
    if (!v) {
        effects::showBlack();
    } else {
        switcher::onPowerOn();
    }
    settings::saveCfg();
    mqtt().markDirty();
}

// JSON с параметрами текущего эффекта (ответ /api/effect, /api/next
// и /api/prev)
String effectJson() {
    String json;
    json.reserve(64);
    json += "{\"status\":\"ok\",\"effect\":";
    json += curEff;
    json += ",\"scale\":";
    json += effs[curEff].scale;
    json += ",\"speed\":";
    json += effs[curEff].speed;
    json += ",\"fav\":";
    json += effs[curEff].fav ? 1 : 0;
    json += "}";
    return json;
}

// Полное состояние для GET /api/state
String stateJson() {
    String json;
    json.reserve(288);
    json += "{\"power\":";
    json += cfg.power ? 1 : 0;
    json += ",\"bright\":";
    json += cfg.bright;
    json += ",\"effect\":";
    json += curEff;
    json += ",\"scale\":";
    json += effs[curEff].scale;
    json += ",\"speed\":";
    json += effs[curEff].speed;
    json += ",\"fav\":";
    json += effs[curEff].fav ? 1 : 0;
    // Сумма избранных по всем эффектам - политика "минимум одна
    // звезда" на клиенте (тост без POST при снятии последней)
    json += ",\"favTotal\":";
    json += switcher::favCount();
    json += ",\"autoCh\":";
    json += cfg.autoCh ? 1 : 0;
    json += ",\"rndCh\":";
    json += cfg.rndCh ? 1 : 0;
    json += ",\"prdCh\":";
    json += cfg.prdCh;
    json += ",\"turnOff\":";
    json += cfg.turnOff ? 1 : 0;
    json += ",\"offTmr\":";
    json += cfg.offTmr;
    json += ",\"ledAm\":";
    json += cfg.ledAm;
    json += ",\"ip\":\"";
    json += escapeJson(wifi::ipText());
    json += "\",\"ssid\":\"";
    json += escapeJson(wifi::ssidText());
    // состояние MQTT (not_configured/connecting/connected/error)
    json += "\",\"mqtt\":\"";
    json += mqtt().stateCode();
    // калибровочная карта: записана или работает fallback
    json += "\",\"calib\":";
    json += calibValid ? "true" : "false";
    // идет ли прямо сейчас режим калибровки (лента под управлением :443)
    json += ",\"active\":";
    json += calibActive ? "true" : "false";
    json += ",\"uptime\":";
    json += (uint32_t)(millis() / 1000);
    // 20-е поле: температура кристалла (сенсор C3). Сенсор может
    // отдать NaN - в JSON уходит null, морда и MQTT показывают "-"
    json += ",\"temp\":";
    const float chipTemp = temperatureRead();
    if (isnan(chipTemp)) {
        json += "null";
    } else {
        json += String(chipTemp, 1);
    }
    json += "}";
    return json;
}

// Начало HTML-страницы: мобильная (телефон - основной клиент), без внешних
// ресурсов и CDN. Токены темы (блок :root) самодостаточны: копия блока уже
// живет в src/calib_page.h, при правке токенов синхронизировать оба файла
// вручную. Тема одна - темная (гирлянда = вечер), светлой нет ни при каких
// prefers-color-scheme.
const char PAGE_HEAD[] =
    "<!DOCTYPE html><html lang=\"ru\"><head>"
    "<meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1, "
    "viewport-fit=cover\">"
    "<title>GyverTwink</title>"
    "<meta name=\"theme-color\" content=\"#0f172a\">"
    "<link rel=\"icon\" href=\"data:,\">"
    "<style>"
    // ---- Токены дизайн-системы (переиспользуемый блок) ----
    ":root{color-scheme:dark;"
    "--bg:#0f172a;--card:#1b2336;--card2:#232c44;--bd:#2e3b57;"
    "--tx:#f1f5f9;--mut:#94a3b8;--acc:#f59e0b;--onacc:#1a1206;"
    "--ok:#22c55e;--err:#f87171;--wrn:#eab308;--ring:#93c5fd;"
    "--foc:rgba(147,197,253,.4);--r1:10px;--r2:14px;--r3:20px;"
    "--sh:0 8px 24px rgba(2,6,23,.5)}"
    // ---- Базовые стили ----
    "*{box-sizing:border-box}html{-webkit-text-size-adjust:100%}"
    "body{margin:0 auto;max-width:600px;"
    // U39: сначала фиксированный отступ (браузеры без env()),
    // затем calc-вариант перекрывает его там, где env() есть
    "padding:14px 14px 84px;"
    "padding:14px 14px calc(84px + env(safe-area-inset-bottom));"
    "background:var(--bg);color:var(--tx);"
    "font:16px/1.5 system-ui,-apple-system,\"Segoe UI\",Roboto,sans-serif;"
    "overscroll-behavior-y:contain;-webkit-tap-highlight-color:transparent}"
    // safe-area в ландшафте (челка слева/справа); старые WebView
    // без max() игнорируют правило целиком, базовый padding выше остается
    "@supports (padding:max(1px,2px)){body{"
    "padding-left:max(14px,env(safe-area-inset-left));"
    "padding-right:max(14px,env(safe-area-inset-right))}}"
    "h1{font-size:21px;margin:0}h2{font-size:16px;margin:0}"
    // версия прошивки рядом с названием шапки, приглушенно (была в футере)
    ".ver{font-size:13px;font-weight:400;color:var(--mut)}"
    ".card{background:var(--card);border:1px solid var(--bd);"
    "border-radius:var(--r2);padding:16px;margin:12px 0;box-shadow:var(--sh)}"
    "a{color:var(--ring)}p{margin:8px 0}"
    ".hint{font-size:13px;color:var(--mut);line-height:1.45;margin:8px 0 0}"
    "code{background:var(--card2);border:1px solid var(--bd);border-radius:6px;"
    "padding:1px 6px;font-size:14px}"
    "button{font:inherit;color:var(--tx)}"
    "button:focus-visible,a:focus-visible,input:focus-visible,"
    "h2:focus-visible,.ecard:focus-visible{outline:3px solid var(--ring);"
    "outline-offset:2px}"
    ".sec{display:flex;align-items:center;gap:8px;margin:0 0 10px;"
    "font-size:16px;font-weight:700}"
    ".mtop{margin-top:12px}"
    // ---- Шапка: название и чипы статуса ----
    ".hdr{display:flex;flex-wrap:wrap;align-items:center;gap:10px;"
    "margin:2px 0 12px}"
    ".hdr svg{flex:none}"
    // U30: чипы переносятся на свою строку при нехватке места рядом
    // с h1 (широкий flex-basis), чип IP не вылезает на 320-360px
    ".chips{display:flex;flex-wrap:wrap;gap:6px;margin-top:8px;"
    "min-width:0;flex:1 1 160px}"
    ".chip{display:inline-flex;align-items:center;gap:6px;max-width:190px;"
    "min-width:0;"
    "padding:4px 11px;border:1px solid var(--bd);border-radius:999px;"
    "background:var(--card);font-size:13px;color:var(--mut)}"
    // U31: усечение IP перевешано на #st_ip явно - селектор
    // span:last-child ловил визуально-скрытый спан и не работал
    "#st_ip{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
    // U25: при отказе опроса чип IP подсвечивается рамкой ошибки,
    // состояние дублируется визуально-скрытым текстом для скринридера
    ".chip.err{border-color:var(--err)}"
    ".sr{position:absolute;width:1px;height:1px;margin:-1px;"
    "padding:0;overflow:hidden;clip:rect(0,0,0,0);clip-path:inset(50%);"
    "white-space:nowrap;border:0}"
    ".dot{display:inline-block;width:8px;height:8px;border-radius:50%;"
    "background:var(--mut);flex:none}"
    ".dot-ok{background:var(--ok)}.dot-err{background:var(--err)}"
    ".dot-wrn{background:var(--wrn)}"
    ".dot-live{background:var(--ok);animation:pulse 2.2s ease-in-out infinite}"
    "@keyframes pulse{50%{opacity:.35}}"
    ".calibbn{display:none;gap:10px;align-items:flex-start;background:var(--card);"
    "border:1px solid var(--wrn);border-radius:var(--r2);padding:14px 16px;"
    "margin:12px 0;font-size:14px;line-height:1.45}"
    ".calibbn svg{flex:none;color:var(--wrn);margin-top:1px}"
    "body.calib .calibbn{display:flex}"
    "body.calib .lock{opacity:.45;pointer-events:none;filter:saturate(.35)}"
    ".okbn{display:flex;gap:10px;align-items:flex-start;background:var(--card);"
    "border:1px solid var(--ok);border-radius:var(--r2);padding:14px 16px;"
    "margin:12px 0;font-size:14px;line-height:1.5}"
    ".okbn svg{flex:none;color:var(--ok);margin-top:1px}"
    // ---- Строки-тумблеры ----
    ".row{display:flex;align-items:center;justify-content:space-between;"
    "gap:12px;padding:12px 0;border-bottom:1px solid var(--bd)}"
    ".row:last-of-type{border-bottom:0}"
    ".rlab{display:flex;flex-direction:column;gap:1px;min-width:0}"
    ".rname{font-size:15.5px;font-weight:600}"
    ".rhint{font-size:13px;color:var(--mut);line-height:1.4}"
    // ---- Переключатели (role=switch, зона клика расширена ::before) ----
    ".sw{flex:none;width:62px;height:40px;border-radius:999px;background:var(--bd);"
    "border:none;padding:0;position:relative;cursor:pointer;"
    "transition:background .18s}"
    ".sw::before{content:\"\";position:absolute;inset:-6px}"
    ".sw::after{content:\"\";position:absolute;top:6px;left:6px;width:28px;"
    "height:28px;border-radius:50%;background:#fff;"
    "box-shadow:0 1px 3px rgba(0,0,0,.4);transition:left .18s}"
    ".sw[aria-checked=\"true\"]{background:var(--acc)}"
    ".sw[aria-checked=\"true\"]::after{left:28px}"
    ".sw.big{width:86px;height:48px}"
    ".sw.big::after{width:36px;height:36px;top:6px}"
    ".sw.big[aria-checked=\"true\"]::after{left:44px}"
    // ---- Слайдеры ----
    ".lr{display:flex;justify-content:space-between;align-items:baseline;"
    "margin:14px 0 2px;font-size:14px;font-weight:600;color:var(--mut)}"
    ".lr .val{font-variant-numeric:tabular-nums;font-size:15px;"
    "font-weight:700;color:var(--tx)}"
    "input[type=range]{-webkit-appearance:none;appearance:none;width:100%;"
    "height:44px;margin:0;background:transparent;cursor:pointer}"
    "input[type=range]::-webkit-slider-runnable-track{height:10px;"
    "border-radius:6px;border:1px solid var(--bd);"
    "background:linear-gradient(90deg,var(--acc) var(--f,50%),"
    "var(--card2) var(--f,50%))}"
    "input[type=range]::-webkit-slider-thumb{-webkit-appearance:none;"
    "width:28px;height:28px;border-radius:50%;background:var(--acc);"
    "border:3px solid var(--card);margin-top:-11px;"
    "box-shadow:0 1px 4px rgba(0,0,0,.35)}"
    "input[type=range]::-moz-range-track{height:10px;border-radius:6px;"
    "border:1px solid var(--bd);background:linear-gradient(90deg,var(--acc) "
    "var(--f,50%),var(--card2) var(--f,50%))}"
    "input[type=range]::-moz-range-thumb{width:22px;height:22px;"
    "border-radius:50%;background:var(--acc);border:3px solid var(--card)}"
    // ---- Кнопки и поля ----
    ".btn{display:inline-flex;align-items:center;justify-content:center;gap:8px;"
    "min-height:46px;padding:10px 16px;border-radius:12px;"
    "border:1px solid var(--bd);background:var(--card2);font-size:15px;"
    "font-weight:600;cursor:pointer;transition:background .15s,transform .1s}"
    ".btn:active{transform:scale(.97)}"
    ".btn svg{width:19px;height:19px;flex:none}"
    ".btn-acc{background:var(--acc);color:var(--onacc);border-color:transparent}"
    ".btn-line{display:flex;width:100%}"
    ".busy{opacity:.55;pointer-events:none}"
    ".fl{display:block;margin:14px 0 6px;font-size:14px;font-weight:600;"
    "color:var(--mut)}"
    ".inp{display:block;width:100%;height:48px;padding:0 14px;"
    "border-radius:12px;background:var(--card2);border:1px solid var(--bd);"
    "color:var(--tx);font:inherit;font-size:16px}"
    ".inp:focus{outline:none;border-color:var(--ring);"
    "box-shadow:0 0 0 3px var(--foc)}"
    // ---- Поле файла прошивки: нативный input[type=file] визуально
    // скрыт (.fwhid, паттерн как .sr), поверх - кнопка выбора и имя
    // файла с усечением. Input остается в DOM и в tab-порядке:
    // фокус с клавиатуры подсвечивает .fwrow соседним селектором ----
    ".fwhid{position:absolute;width:1px;height:1px;margin:-1px;"
    "padding:0;overflow:hidden;clip:rect(0,0,0,0);clip-path:inset(50%);"
    "white-space:nowrap;border:0}"
    ".fwhid:focus-visible + .fwrow{outline:3px solid var(--ring);"
    "outline-offset:2px}"
    ".fwrow{display:flex;align-items:center;gap:10px;min-width:0}"
    ".fwname{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;"
    "white-space:nowrap;font-size:14px;color:var(--mut)}"
    ".fwname.set{color:var(--tx)}"
    // ---- Эффекты ----
    ".egrid{display:grid;grid-template-columns:1fr 1fr;gap:10px;"
    "margin:10px 0 2px}";

// U57: media-запрос одной колонки грида эффектов не литерален -
// собирается в buildPage из GRID_1COL_MAX (config.h): единый порог
// для CSS и JS matchMedia страницы
const char PAGE_HEAD2[] =
    ".ecard{position:relative;display:flex;flex-direction:column;gap:8px;"
    "padding:8px;border-radius:14px;border:2px solid var(--bd);"
    "background:var(--card2);cursor:pointer;text-align:left}"
    ".ecard:active{transform:scale(.97)}"
    // U60: выбор карточки в двух признаках осознанно: aria-pressed
    // красит рамку (семантика состояния), класс on дает кольцо выбора
    ".ecard[aria-pressed=\"true\"]{border-color:var(--acc)}"
    ".ecard.on{box-shadow:0 0 0 3px var(--foc)}"
    ".ecard .prev{display:block;height:40px;border-radius:9px}"
    ".ecard .nm{font-size:13.5px;font-weight:600;line-height:1.25;"
    "padding:0 2px 2px}"
    ".ecard .bd2{position:absolute;top:13px;right:13px;padding:2px 7px;"
    "border-radius:999px;background:rgba(10,15,30,.62);color:#fff;"
    "font-size:12px;font-weight:600;text-transform:uppercase}"
    // Блок параметров активного эффекта: полная строка грида под рядом
    // активной карточки (JS ставит ему grid-row, сам он статичен в
    // конце грида). До первого выбора скрыт целиком (display:none)
    ".epanel{grid-column:1/-1;border:2px solid var(--bd);"
    "border-radius:14px;background:var(--card);padding:2px 10px 12px;"
    "display:none}"
    ".epanel.open{display:block}"
    ".ehead{display:flex;justify-content:space-between;align-items:center;"
    "gap:10px;margin:6px 2px 0}"
    ".enm{font-size:14px;font-weight:700;line-height:1.3;min-width:0}"
    // U46: touch-target звезды 44x44 (было 36)
    ".estar{width:44px;height:44px;display:inline-flex;align-items:center;"
    "justify-content:center;flex:none;background:var(--card);"
    "border:1px solid var(--bd);border-radius:10px;color:var(--mut);"
    "cursor:pointer}"
    ".estar svg{width:20px;height:20px}"
    ".estar[aria-pressed=\"true\"]{color:var(--wrn);border-color:var(--wrn)}"
    // Превью палитр: статические градиенты по paletteArr из palettes.h
    ".p0{background:linear-gradient(90deg,#d21f3c,#ffd166,#2f6df6,#d21f3c)}"
    ".p1{background:linear-gradient(90deg,#e33,#f80,#fd0,#2c2,#2cc,#33f,#93c)}"
    ".p2{background:repeating-linear-gradient(90deg,#e33 0 9%,#151a26 9% 18%,"
    "#fd0 18% 27%,#151a26 27% 36%,#3b3 36% 45%,#151a26 45% 54%,"
    "#2cc 54% 63%,#151a26 63% 72%,#33f 72% 81%,#151a26 81% 90%,"
    "#c3e 90% 100%)}"
    ".p3{background:linear-gradient(90deg,#780000,#b31600,#ff6800,#a71612,"
    "#640067,#100082)}"
    ".p4{background:linear-gradient(90deg,#010004,#01023f,#0100ff,#fff,"
    "#ff1701,#040001)}"
    ".p5{background:linear-gradient(90deg,#fcfcac,#efff3d,#f72d11,#c55213,"
    "#530401,#010101)}"
    ".p6{background:linear-gradient(90deg,#42bac0,#011647,#02688e,#011647,"
    "#041b1c)}"
    ".p7{background:linear-gradient(90deg,#9d1502,#e5f410,#ff2c07,#8e0701,"
    "#e5f410,#872400)}"
    ".p8{background:linear-gradient(90deg,#f92091,#d00107,#f90113,#e02d77,"
    "#f41759,#70001e)}"
    ".p9{background:linear-gradient(90deg,#030648,#0c32bc,#d92301,#f2af0c,"
    "#a12057,#18066c)}"
    ".p10{background:repeating-linear-gradient(90deg,#e33 0 14%,"
    "#f5f0e6 14% 28%)}"
    // ---- Список сетей ----
    ".nets{display:flex;flex-direction:column;gap:8px;margin:10px 0 0}"
    ".net{display:flex;align-items:center;gap:10px;width:100%;min-height:48px;"
    "padding:10px 12px;border:1px solid var(--bd);border-radius:12px;"
    "background:var(--card2);cursor:pointer;text-align:left}"
    ".net.cur{border-color:var(--acc)}"
    ".net .ssidn{overflow:hidden;text-overflow:ellipsis;white-space:nowrap;"
    "font-size:14.5px;font-weight:600}"
    ".lockic{width:15px;height:15px;flex:none;color:var(--mut)}"
    ".bars{display:flex;align-items:flex-end;gap:2px;width:18px;height:14px;"
    "flex:none}"
    ".bars i{width:3px;height:4px;border-radius:1px;background:var(--bd)}"
    ".bars i:nth-child(2){height:7px}"
    ".bars i:nth-child(3){height:10px}"
    ".bars i:nth-child(4){height:14px}"
    ".bars i.on{background:var(--mut)}"
    ".nsig{margin-left:auto;flex:none;font-size:13px;color:var(--mut);"
    "font-variant-numeric:tabular-nums}"
    // ---- Вкладки: нижняя навигация в мобильном стиле. Высота панели -
    // по контенту (6px + кнопка 52px + 6px = 64px, одинакова в любом
    // состоянии браузера); env(safe-area) из геометрии исключен
    // полностью: Chrome Android отдавал его высотой видимой адресной
    // строки, и панель "сдувалась" при скрытии тулбара. На iOS запас
    // под жестовую полосу добавляет @supports-правило ниже (U43) ----
    ".pane{display:none}"
    ".pane.on{display:block}"
    ".tabs{position:fixed;left:0;right:0;bottom:0;z-index:40;width:100%;"
    "display:flex;justify-content:center;"
    "background:var(--card);border-top:1px solid var(--bd);"
    "box-shadow:0 -4px 16px rgba(2,6,23,.18)}"
    // внутренний ряд кнопок: ширина как у body, по центру панели
    ".tabrow{display:flex;width:100%;max-width:600px;"
    "padding:6px 8px}"
    // U65: обертка трех вкладок - отдельный tablist; раскладка
    // панели 1 : 3 (питание : вкладки), высота ряда не меняется
    ".tabtabs{display:flex;flex:3;min-width:0;height:52px}"
    // U43: iOS home-индикатор перекрывал 54% высоты кнопок - запас
    // получают только WebKit-браузеры, Chrome Android остается на 64px
    "@supports (-webkit-touch-callout:none){.tabrow{padding-bottom:"
    "max(6px,env(safe-area-inset-bottom))}}"
    ".tabbtn{position:relative;flex:1;display:flex;flex-direction:column;"
    "align-items:center;justify-content:center;gap:3px;height:52px;"
    "padding:0 2px;border:none;border-radius:12px;background:none;"
    "color:var(--mut);font-size:13px;font-weight:600;line-height:1;"
    "cursor:pointer;white-space:nowrap;touch-action:manipulation;"
    "transition:color .15s}"
    ".tabbtn svg{width:22px;height:22px}"
    ".tabbtn[aria-selected=\"true\"]{color:var(--acc)}"
    ".tabbtn[aria-selected=\"true\"]::before{content:\"\";position:absolute;"
    "top:0;width:36px;height:3px;border-radius:0 0 3px 3px;"
    "background:var(--acc)}"
    // Питание в футере: не вкладка (role=switch), состояние цветом -
    // включено зеленый (--ok, класс on), выключено красный (--err)
    ".pwrbtn{position:relative;flex:1;display:flex;flex-direction:column;"
    "align-items:center;justify-content:center;gap:3px;height:52px;"
    "padding:0 2px;border:none;border-radius:12px;background:none;"
    "color:var(--err);font-size:13px;font-weight:600;line-height:1;"
    "cursor:pointer;white-space:nowrap;touch-action:manipulation;"
    "transition:color .15s}"
    ".pwrbtn svg{width:22px;height:22px}"
    ".pwrbtn.on{color:var(--ok)}"
    ".pwrbtn:disabled{opacity:.45;pointer-events:none}"
    // U68: подписи вкладок и питания не растягивают панель -
    // усечение с ellipsis (при узком экране с подписью "Авто")
    ".tabbtn span,.pwrbtn span{max-width:100%;overflow:hidden;"
    "text-overflow:ellipsis}"
    "@media(max-width:339px){.tabbtn,.pwrbtn{font-size:12px}}"
    // ---- Модал и тост (без alert/confirm) ----
    "#mback{position:fixed;inset:0;z-index:60;display:none;align-items:center;"
    "justify-content:center;padding:24px;background:rgba(4,9,20,.62)}"
    "#mback.open{display:flex}"
    ".modal{width:100%;max-width:340px;background:var(--card);"
    "border:1px solid var(--bd);border-radius:var(--r3);padding:20px;"
    "box-shadow:var(--sh)}"
    ".modal h3{margin:0 0 8px;font-size:16px}"
    ".modal p{font-size:14px;color:var(--mut);line-height:1.5}"
    ".mrow{display:flex;gap:10px;margin-top:16px}"
    ".mrow .btn{flex:1}"
    // U24: тост выше панели вкладок (высота панели + 24px), сам тапы
    // не перехватывает. U39: fallback перед calc для браузеров без env()
    "#toast{position:fixed;left:50%;pointer-events:none;"
    "bottom:88px;"
    "bottom:calc(88px + env(safe-area-inset-bottom));z-index:70;"
    "max-width:min(92vw,420px);padding:12px 18px;border:1px solid var(--bd);"
    "border-radius:12px;background:var(--card);box-shadow:var(--sh);"
    "font-size:14px;text-align:center;opacity:0;visibility:hidden;"
    "transform:translate(-50%,16px);"
    "transition:opacity .25s,transform .25s,visibility .25s}"
    "#toast.show{opacity:1;visibility:visible;transform:translate(-50%,0)}"
    "#toast.err{border-color:var(--err)}"
    // ---- Прогресс OTA-аплоада (карточка "Обновление прошивки") ----
    ".fwbar{display:none;height:14px;margin:12px 0 0;"
    "border:1px solid var(--bd);border-radius:7px;background:var(--card2);"
    "overflow:hidden}"
    ".fwbar.on{display:block}"
    ".fwbar i{display:block;height:100%;width:0;background:var(--acc);"
    "transition:width .25s}"
    "@media(prefers-reduced-motion:reduce){*{animation:none!important;"
    "transition:none!important}}";

// U61: общий терминатор head выделен в отдельную константу - все три
// билдера (buildPage, buildSavedPage, buildErrorPage) вставляют его
// явно. PAGE_HEAD открывает <style> и кончается CSS-правилами,
// PAGE_HEAD2 - только CSS-правила без терминатора: сборка страницы
// без PAGE_HEAD2 больше не оставляет незакрытый <style>
const char PAGE_HEAD_END[] = "</style></head><body>";

const char PAGE_TAIL[] = "</body></html>";

}  // namespace

// ----------------------------------------------------------------------------
// Инициализация и основной цикл
// ----------------------------------------------------------------------------

void Net::begin() {
    // Заголовки для проверки Origin/Referer (CSRF)
    static const char* kCollectedHeaders[] = {"Origin", "Referer"};
    server_.collectHeaders(kCollectedHeaders,
                           sizeof(kCollectedHeaders) / sizeof(kCollectedHeaders[0]));

    registerHandlers();

    // Сетевой стек уже поднят в wifi::begin() (WiFi.mode), сокеты открываем
    // строго после него
    server_.begin();
}

void Net::update() {
    pollScan(millis());

    // Отложенная перезагрузка после сохранения настроек WiFi или
    // успешного OTA-аплоада (страница/ответ успевают уйти клиенту)
    if (savePendingReboot_ && (int32_t)(millis() - rebootAtMs_) >= 0) {
        Serial.println("[net] отложенная перезагрузка");
        ESP.restart();
    }

    server_.handleClient();
}

// ----------------------------------------------------------------------------
// Проверки запросов (CSRF, DNS rebinding)
// ----------------------------------------------------------------------------

String Net::requestHost() const {
    String host = server_.hostHeader();
    const int colon = host.indexOf(':');
    if (colon >= 0) {
        host = host.substring(0, colon);
    }
    host.toLowerCase();
    return host;
}

bool Net::requestHostOk() const {
    // Хост должен быть IP одного из интерфейсов или именем mDNS;
    // чужой Host отсекает DNS rebinding
    const String host = requestHost();
    return host == WiFi.localIP().toString() ||
           host == WiFi.softAPIP().toString() ||
           host == String(MDNS_HOSTNAME) ||
           host == String(MDNS_HOSTNAME) + ".local";
}

bool Net::requestAuthorized(bool isPost) {
    if (!requestHostOk()) {
        return false;
    }
    if (!isPost) {
        // GET без Origin допускается: прямые заходы по IP
        return true;
    }
    // Для POST: если браузер прислал Origin или Referer, их хост обязан
    // совпадать с Host, иначе запрос пришел со сторонней страницы (CSRF)
    const String host = requestHost();
    const String origin = server_.header("Origin");
    const String referer = server_.header("Referer");
    if (origin.length() > 0 && hostFromUrl(origin) != host) {
        return false;
    }
    if (referer.length() > 0 && hostFromUrl(referer) != host) {
        return false;
    }
    return true;
}

bool Net::parseArgUint(const char* name, long minV, long maxV, long* out) const {
    const String s = server_.arg(name);
    if (s.length() == 0 || s.length() > WEB_ARG_MAX_DIGITS) {
        return false;
    }
    long v = 0;
    for (size_t i = 0; i < s.length(); ++i) {
        const char c = s.charAt(i);
        if (c < '0' || c > '9') {
            return false;
        }
        v = v * 10 + (c - '0');
    }
    if (v < minV || v > maxV) {
        return false;
    }
    *out = v;
    return true;
}

// ----------------------------------------------------------------------------
// Скан сетей (асинхронный, чтобы не блокировать loop и эффекты)
// ----------------------------------------------------------------------------

void Net::pollScan(uint32_t nowMs) {
    if (scanPhase_ != ScanPhase::Running) {
        return;
    }
    const int16_t result = WiFi.scanComplete();
    if (result == WIFI_SCAN_RUNNING) {
        if ((nowMs - scanStartMs_) > WIFI_SCAN_TIMEOUT_MS) {
            // Зависший скан сбрасываем, следующий запрос запустит заново
            WiFi.scanDelete();
            scanPhase_ = ScanPhase::Idle;
        }
        return;
    }
    if (result < 0) {  // WIFI_SCAN_FAILED
        WiFi.scanDelete();
        scanPhase_ = ScanPhase::Idle;
        return;
    }
    buildScanJson(result);
    WiFi.scanDelete();
    scanPhase_ = ScanPhase::Ready;
}

void Net::buildScanJson(int16_t networkCount) {
    // Top-N по RSSI среди всех найденных сетей. Дедупликация по SSID.
    String ssids[WIFI_SCAN_MAX_NETWORKS];
    int32_t rssis[WIFI_SCAN_MAX_NETWORKS];
    uint8_t secures[WIFI_SCAN_MAX_NETWORKS];
    uint8_t found = 0;

    for (int16_t i = 0; i < networkCount; ++i) {
        const String ssid = WiFi.SSID(i);
        if (ssid.length() == 0) {
            continue;  // скрытые сети в списке бесполезны
        }
        bool duplicate = false;
        for (uint8_t j = 0; j < found; ++j) {
            if (ssids[j] == ssid) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        const int32_t rssi = WiFi.RSSI(i);
        const uint8_t secure = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN) ? 1 : 0;

        // Позиция вставки по убыванию RSSI
        uint8_t pos = 0;
        while (pos < found && rssis[pos] >= rssi) {
            ++pos;
        }
        if (found < WIFI_SCAN_MAX_NETWORKS) {
            // Место еще есть: сдвигаем хвост вправо и расширяем список
            uint8_t move = found;
            while (move > pos) {
                ssids[move] = ssids[move - 1];
                rssis[move] = rssis[move - 1];
                secures[move] = secures[move - 1];
                --move;
            }
            ++found;
        } else {
            // Список полон: слабейшую запись вытесняем, только если
            // новая сильнее
            if (pos >= WIFI_SCAN_MAX_NETWORKS) {
                continue;
            }
            uint8_t move = WIFI_SCAN_MAX_NETWORKS - 1;
            while (move > pos) {
                ssids[move] = ssids[move - 1];
                rssis[move] = rssis[move - 1];
                secures[move] = secures[move - 1];
                --move;
            }
        }
        ssids[pos] = ssid;
        rssis[pos] = rssi;
        secures[pos] = secure;
    }

    String json = "{\"status\":\"ok\",\"networks\":[";
    for (uint8_t i = 0; i < found; ++i) {
        if (i > 0) {
            json += ",";
        }
        json += "{\"ssid\":\"";
        json += escapeJson(ssids[i]);
        json += "\",\"rssi\":";
        json += rssis[i];
        json += ",\"secure\":";
        json += secures[i] ? "true" : "false";
        json += "}";
    }
    json += "]}";
    scanJson_ = json;
}

// ----------------------------------------------------------------------------
// Веб-морда
// ----------------------------------------------------------------------------

String Net::buildPage(bool mqttSaved) {
    // Текущий SSID: активное подключение или сохраненный
    const String currentSsid = wifi::ssidText();

    // Настройки MQTT для полей формы
    char mqttHost[MQTT_HOST_LEN + 1];
    uint16_t mqttPort = 0;
    char mqttUser[MQTT_USER_LEN + 1];
    settings::loadMqttHost(mqttHost, sizeof(mqttHost));
    settings::loadMqttPort(&mqttPort);
    settings::loadMqttUser(mqttUser, sizeof(mqttUser));

    // A15/A17: страница отдается в клиент кусками по мере сборки
    // (chunked) - пик heap равен размеру одного куска, а не всей
    // страницы. Буфер под кусок выделяется один раз (reserve), html = ""
    // в flush сохраняет емкость - realloc на каждый кусок не стреляет.
    // Метод НЕ const (сетевой вывод), возврат String() не используется:
    // содержимое уже отправлено кусками
    String html;
    html.reserve(WEB_PAGE_CHUNK);
    const auto flush = [this, &html]() {
        if (html.length() == 0) {
            return;
        }
        server_.chunkWrite(html.c_str(), html.length());
        html = "";
    };
    html += PAGE_HEAD;
    // U57: media-запрос одной колонки собирается из константы - тот же
    // порог, что и JS matchMedia ниже (GRID_1COL_MAX, config.h)
    html += "@media(max-width:";
    html += GRID_1COL_MAX;
    html += "px){.egrid{grid-template-columns:1fr}}";
    html += PAGE_HEAD2;
    html += PAGE_HEAD_END;
    if (html.length() >= WEB_PAGE_CHUNK) flush();

    // Шапка: название (версия прошивки рядом, приглушенно - переехала
    // из удаленного футера) и единственный чип IP со встроенным
    // индикатором связи (пульс точки = опрос /api/state жив). Остальные
    // статусы (сеть, MQTT, карта, аптайм) живут на вкладке Настройки,
    // у своих секций; баннер активной калибровки остается глобальным
    html += "<div class=\"hdr\">";
    html += "<svg width=\"22\" height=\"22\" viewBox=\"0 0 24 24\" "
            "aria-hidden=\"true\">"
            "<path fill=\"var(--acc)\" d=\"M12 1l2.4 8.6L23 12l-8.6 2.4L12 23"
            "l-2.4-8.6L1 12l8.6-2.4z\"/></svg>";
    html += "<h1>GyverTwink <span class=\"ver\">";
    html += FW_VERSION;
    // Дата сборки макросом __DATE__ - тот же формат, что в баннере
    // последовательного порта; стиль .ver один на версию и дату
    html += ", сборка: ";
    html += __DATE__;
    html += "</span></h1>";
    html += "<div class=\"chips\">"
            "<span class=\"chip\" id=\"ipchip\">"
            "<span class=\"dot dot-live\" id=\"liveDot\" aria-hidden=\"true\">"
            "</span><span id=\"st_ip\">IP: -</span>"
            // U40: статус "нет связи" анонсируется скринридером
            "<span class=\"sr\" id=\"sr_ip\" aria-live=\"polite\"></span>"
            "</span>"
            "</div></div>";

    // Баннер активной калибровки: лента под управлением страницы :443,
    // карточки .lock приглушаются (body.calib в JS)
    html += "<div class=\"calibbn\" role=\"status\">"
            "<svg width=\"20\" height=\"20\" viewBox=\"0 0 24 24\" "
            "fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" "
            "aria-hidden=\"true\">"
            "<path d=\"M10.3 3.9 1.8 18a2 2 0 0 0 1.7 3h17a2 2 0 0 0 1.7-3"
            "L13.7 3.9a2 2 0 0 0-3.4 0z\"/>"
            "<path d=\"M12 9v4\"/><path d=\"M12 17h.01\"/></svg>"
            "<span>Идет калибровка карты: управление эффектами временно "
            "недоступно, лентой управляет вкладка калибровки.</span></div>";

    // Баннер после сохранения MQTT (redirect /?saved=mqtt)
    if (mqttSaved) {
        html += "<div class=\"okbn\" role=\"status\">"
                "<svg width=\"20\" height=\"20\" viewBox=\"0 0 24 24\" "
                "fill=\"none\" stroke=\"currentColor\" stroke-width=\"2.5\" "
                "aria-hidden=\"true\">"
                "<path d=\"M20 6 9 17l-5-5\"/></svg>"
                "<span>Настройки MQTT сохранены и применены.</span></div>";
    }

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Вкладка "Эффекты" (по умолчанию): яркость и сетка эффектов;
    // питание живет отдельной кнопкой в нижней панели (вне вкладок)
    html += "<div class=\"pane\" id=\"pane-eff\" role=\"tabpanel\" "
            "aria-labelledby=\"tab-eff\">";
    // Эффект: подсказка, яркость (слайдер с живым процентом, отправка
    // с debounce) и сетка 22 палитр с CSS-превью; карточки и панель
    // параметров собирает JS. Звезда, масштаб и скорость живут в
    // .epanel - полосе во всю ширину грида под рядом активной
    // карточки; отдельных контролов в карточке нет. Имя текущего
    // эффекта показывает #epname панели, дубль в карточке убран
    html += "<div class=\"card lock\"><h2 class=\"sec\" tabindex=\"-1\">"
            "Эффект</h2>";
    html += "<p class=\"hint\">Звезда добавляет эффект в список "
            "автосмены. Масштаб и скорость настраиваются "
            "независимо для каждого эффекта.</p>";
    // Яркость: слайдер с живым процентом, отправка с debounce 220 мс.
    // U70: стартовое значение из cfg - слайдер не прыгает при загрузке
    html += "<label class=\"lr\" for=\"bright\"><span>Яркость</span>"
            "<span class=\"val\" id=\"bright_v\">-</span></label>"
            "<input type=\"range\" id=\"bright\" min=\"0\" max=\"255\" value=\"";
    html += cfg.bright;
    html += "\" aria-label=\"Яркость\">";
    html += "<div class=\"egrid\" id=\"egrid\" role=\"group\" "
            "aria-label=\"Выбор эффекта\"></div>";
    html += "</div></div>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Вкладка "Автоматизация": автосмена, случайный порядок, период,
    // сон с таймером
    html += "<div class=\"pane\" id=\"pane-auto\" role=\"tabpanel\" "
            "aria-labelledby=\"tab-auto\">";
    html += "<div class=\"card\"><h2 class=\"sec\" tabindex=\"-1\">"
            "Автоматизация</h2>";
    html += "<div class=\"row\">"
            "<div class=\"rlab\"><span class=\"rname\">Автосмена</span>"
            "<span class=\"rhint\">Периодическая смена эффектов</span></div>"
            "<button type=\"button\" class=\"sw\" id=\"auto\" "
            "role=\"switch\" aria-checked=\"false\" "
            "aria-label=\"Автосмена эффектов\"></button></div>";
    html += "<div class=\"row\">"
            "<div class=\"rlab\"><span class=\"rname\">Случайный порядок"
            "</span>"
            "<span class=\"rhint\">Вместо последовательного перебора"
            "</span></div>"
            "<button type=\"button\" class=\"sw\" id=\"rnd\" "
            "role=\"switch\" aria-checked=\"false\" "
            "aria-label=\"Случайный порядок смены\"></button></div>";
    html += "<label class=\"lr\" for=\"period\">"
            "<span>Период смены, минут</span></label>"
            "<input class=\"inp\" type=\"number\" id=\"period\" min=\"1\" "
            "max=\"";
    html += PERIOD_MAX_MINUTES;
    // стартовое значение - фактический cfg (не константа), поле не
    // мигает до первого опроса
    html += "\" value=\"";
    html += cfg.prdCh;
    html += "\" inputmode=\"numeric\" aria-label=\"Период смены в минутах\">";
    // Строка сна и минуты таймера гаснут при активной калибровке:
    // сон не должен рвать прогон из интерфейса (U2)
    html += "<div class=\"row lock\">"
            "<div class=\"rlab\"><span class=\"rname\">Сон</span>"
            "<span class=\"rhint\">Выключить гирлянду по таймеру</span></div>"
            "<button type=\"button\" class=\"sw\" id=\"sleep\" "
            "role=\"switch\" aria-checked=\"false\" "
            "aria-label=\"Таймер сна\"></button></div>";
    html += "<label class=\"lr\" for=\"offtmr\">"
            "<span>Через сколько минут выключить</span></label>"
            "<input class=\"inp lock\" type=\"number\" id=\"offtmr\" min=\"1\" "
            "max=\"";
    html += PERIOD_MAX_MINUTES;
    // стартовое значение - фактический cfg, как у period выше
    html += "\" value=\"";
    html += cfg.offTmr;
    html += "\" inputmode=\"numeric\" aria-label=\"Таймер сна в минутах\">"
            "</div>";
    html += "</div>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Вкладка "Настройки": лента, WiFi, MQTT, калибровка
    html += "<div class=\"pane\" id=\"pane-set\" role=\"tabpanel\" "
            "aria-labelledby=\"tab-set\">";

    // Число диодов: смена требует пересета ленты, подтверждение -
    // inline-модал (mback), без alert/confirm. При активной калибровке
    // карточка гаснет вместе с остальными .lock (U2)
    html += "<div class=\"card lock\"><h2 class=\"sec\" tabindex=\"-1\">"
            "Лента</h2>";
    html += "<label class=\"lr\" for=\"ledam\"><span>Число диодов</span>"
            "<span class=\"val\" id=\"ledam_v\">-</span></label>"
            "<input class=\"inp\" type=\"number\" id=\"ledam\" min=\"1\" "
            "max=\"";
    html += LED_MAX;
    html += "\" value=\"";
    html += DEFAULT_LED_AM;
    html += "\" inputmode=\"numeric\" aria-label=\"Число диодов ленты\">";
    html += "<div class=\"mrow mtop\">"
            "<button type=\"button\" class=\"btn btn-acc\" id=\"ledamBtn\">"
            "Применить</button></div>"
            "<p class=\"hint\">Диапазон 1-";
    html += LED_MAX;
    html += ". Смена числа диодов перезапускает ленту.</p>";
    // Температура кристалла (строка "ЦП:") и аптайм: у секции
    // устройства. temp - 20-е поле /api/state, NaN сенсора - прочерк
    html += "<p class=\"hint\">ЦП: <span id=\"st_temp\">-</span></p>";
    // Аптайм: переехал из шапки, живет у секции устройства
    html += "<p class=\"hint\">Аптайм: <span id=\"st_up\">-</span></p></div>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Настройка WiFi: скан сетей (список с уровнем сигнала, выбор
    // подставляется в ручной ввод). Сохранение зависит от режима:
    // из портала - живое подключение без ребута (тексты кнопки и
    // подсказки ниже собираются по факту), из сети - с перезагрузкой.
    // Единственное поле-источник имени сети для /save - ручной ввод
    // (см. handleSave), список сетей подставляет в него значение
    const bool portalMode = wifi::inPortal();
    html += "<div class=\"card\"><h2 class=\"sec\">Сеть Wi-Fi</h2>"
            "<p class=\"hint\"><span id=\"st_net\">(загрузка...)</span></p>";
    html += "<button type=\"button\" class=\"btn\" id=\"scanBtn\">"
            "<svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" "
            "stroke-width=\"2\" aria-hidden=\"true\">"
            "<path d=\"M21 12a9 9 0 1 1-3-6.7\"/>"
            "<path d=\"M21 3v6h-6\"/></svg>"
            "Поиск сетей</button>";
    // Список сетей до первого поиска: осмысленное пустое состояние,
    // скан стартует только по кнопке (автозапуска нет)
    html += "<p class=\"hint\" id=\"scanst\">Нажмите \"Поиск сетей\", "
            "чтобы показать доступные сети.</p>";
    html += "<div class=\"nets\" id=\"nets\" aria-label=\"Найденные сети\">"
            "</div>";
    html += "<form method=\"post\" action=\"/save\">";
    html += "<label class=\"fl\" for=\"ssidm\">Имя сети (SSID)</label>"
            "<input class=\"inp\" id=\"ssidm\" name=\"ssid_manual\" "
            "maxlength=\"32\" required autocomplete=\"off\" "
            "autocapitalize=\"none\" autocorrect=\"off\" spellcheck=\"false\" "
            "value=\"";
    html += escapeHtml(currentSsid);
    html += "\">";
    html += "<label class=\"fl\" for=\"passw\">Пароль</label>"
            "<input class=\"inp\" type=\"password\" id=\"passw\" "
            "name=\"pass\" maxlength=\"64\" autocomplete=\"new-password\">";
    html += "<p class=\"hint\">Пустой пароль при том же имени сети - "
            "не менять пароль; для новой открытой сети - оставьте поле "
            "пустым.</p>";
    html += "<button type=\"submit\" class=\"btn btn-acc btn-line mtop\">";
    // Тексты честны в обоих режимах (W3): в портале сохранение
    // подключает живьем, из работающей сети - перезагружает
    html += portalMode ? "Сохранить и подключить"
                       : "Сохранить и перезагрузить";
    html += "</button>";
    if (portalMode) {
        html += "<p class=\"hint\">После сохранения устройство сразу "
                "попробует подключиться к указанной сети, без "
                "перезагрузки. Точка доступа ";
        html += AP_SSID;
        html += " погаснет через несколько секунд после успеха; если "
                "подключение не удастся, точка откроется снова "
                "(http://192.168.4.1).</p>";
    } else {
        html += "<p class=\"hint\">После сохранения устройство перезагрузится "
                "и подключится к указанной сети. Если подключение не удастся, "
                "снова откроется точка доступа ";
        html += AP_SSID;
        html += " (http://192.168.4.1).</p>";
    }
    // страница доступна и по mDNS-имени (в STA-режиме); U37: на
    // Android mDNS в браузере обычно не работает
    html += "<p class=\"hint\">Страница также доступна по имени: "
            "<a href=\"http://";
    html += MDNS_HOSTNAME;
    html += ".local/\">http://";
    html += MDNS_HOSTNAME;
    html += ".local/</a> (имя работает на ПК; в режиме точки доступа "
            "открывайте http://192.168.4.1).</p></form></div>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Настройка MQTT: применяется сразу, без перезагрузки (как BusyBar)
    html += "<div class=\"card\"><h2 class=\"sec\">MQTT-брокер</h2>"
            "<p class=\"hint\">"
            "<span class=\"dot\" id=\"mqttDot\" aria-hidden=\"true\"></span> "
            "<span id=\"st_mqtt\">(загрузка...)</span></p>";
    html += "<form method=\"post\" action=\"/mqtt\">";
    html += "<label class=\"fl\" for=\"mhost\">Хост</label>"
            "<input class=\"inp\" id=\"mhost\" name=\"mqtt_host\" "
            "autocapitalize=\"none\" autocorrect=\"off\" spellcheck=\"false\" "
            "maxlength=\"";
    html += MQTT_HOST_LEN;
    html += "\" value=\"";
    html += escapeHtml(mqttHost);
    html += "\" placeholder=\"например 192.168.1.60\" autocomplete=\"off\">";
    html += "<label class=\"fl\" for=\"mport\">Порт</label>"
            "<input class=\"inp\" type=\"number\" id=\"mport\" "
            "name=\"mqtt_port\" min=\"1\" max=\"65535\" value=\"";
    html += mqttPort;
    html += "\">";
    html += "<label class=\"fl\" for=\"muser\">Пользователь</label>"
            "<input class=\"inp\" id=\"muser\" name=\"mqtt_user\" "
            "autocapitalize=\"none\" autocorrect=\"off\" spellcheck=\"false\" "
            "maxlength=\"";
    html += MQTT_USER_LEN;
    html += "\" value=\"";
    html += escapeHtml(mqttUser);
    html += "\" autocomplete=\"off\">";
    html += "<label class=\"fl\" for=\"mpass\">Пароль</label>"
            "<input class=\"inp\" type=\"password\" id=\"mpass\" "
            "name=\"mqtt_pass\" maxlength=\"";
    html += MQTT_PASS_LEN;
    html += "\" autocomplete=\"new-password\">";
    html += "<button type=\"submit\" class=\"btn btn-acc btn-line mtop\">"
            "Сохранить настройки</button>";
    html += "<p class=\"hint\">Применяется сразу, без перезагрузки. "
            "Пустой пароль при том же хосте - прежний пароль.</p>";
    html += "</form></div>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Обновление прошивки по воздуху (веб-аплоад). Образ - тот же
    // firmware.bin, что шьется по проводу; заливка через POST /update,
    // лента на время записи гаснет. Класс lock: при активной
    // калибровке карточка недоступна (запись во flash против
    // TLS-сервера калибровки недопустима, сервер тоже откажет)
    html += "<div class=\"card lock\"><h2 class=\"sec\" tabindex=\"-1\">"
            "Обновление прошивки</h2>";
    html += "<label class=\"fl\" for=\"fwfile\">Файл образа (.bin)</label>"
            // Нативный input[type=file] скрыт классом .fwhid, но остается
            // в DOM с тем же id: аплоад читает $('fwfile').files[0],
            // POST /update не меняется. Поверх - кнопка выбора и имя
            "<input class=\"fwhid\" type=\"file\" id=\"fwfile\" "
            "accept=\".bin\" aria-label=\"Файл образа (.bin)\">"
            "<div class=\"fwrow\">"
            "<button type=\"button\" class=\"btn\" id=\"fwpick\">"
            "<svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" "
            "stroke-width=\"2\" aria-hidden=\"true\">"
            "<path d=\"M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12"
            "a2 2 0 0 0 2-2V8z\"/><path d=\"M14 2v6h6\"/></svg>"
            "Выбрать файл</button>"
            "<span class=\"fwname\" id=\"fwname\">Файл не выбран</span>"
            "</div>";
    html += "<button type=\"button\" class=\"btn btn-acc btn-line mtop\" "
            "id=\"fwbtn\">Обновить</button>";
    html += "<div class=\"fwbar\" id=\"fwbar\" aria-hidden=\"true\">"
            "<i id=\"fwfill\"></i></div>";
    html += "<p class=\"hint\" id=\"fwst\">На время загрузки лента гаснет и "
            "страница занята: не закрывайте ее до конца обновления.</p>"
            "</div>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Ссылка на HTTPS-страницу калибровки карты (порт 443). Статический
    // href собран из MDNS_HOSTNAME; JS ниже перепишет его на фактический
    // location.hostname после загрузки страницы
    html += "<div class=\"card\"><h2 class=\"sec\">Калибровка карты</h2>"
            "<p class=\"hint\"><span id=\"st_calib\">Карта: -</span></p>";
    html += "<a class=\"btn btn-acc btn-line\" id=\"caliblink\" "
            "href=\"https://";
    html += MDNS_HOSTNAME;
    html += ".local/\">";
    html += "<svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" "
            "stroke-width=\"2\" aria-hidden=\"true\">"
            "<path d=\"M18 13v6a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V8"
            "a2 2 0 0 1 2-2h6\"/>"
            "<path d=\"M15 3h6v6\"/><path d=\"M10 14 21 3\"/></svg>"
            "Открыть калибровку</a>";
    html += "<p class=\"hint\">Страница работает по HTTPS (порт 443) с "
            "самоподписанным сертификатом: при первом входе браузер "
            "покажет предупреждение, нажмите \"Дополнительно\" и "
            "\"Перейти на сайт\" (принять сертификат нужно один раз). "
            "Камера браузера доступна только по HTTPS.</p></div>";
    html += "</div>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Модал подтверждения смены числа диодов (без alert/confirm)
    html += "<div id=\"mback\"><div class=\"modal\" role=\"dialog\" "
            "aria-modal=\"true\" aria-labelledby=\"mtitle\">"
            "<h3 id=\"mtitle\">Смена числа диодов</h3>"
            "<p id=\"mtext\">-</p>"
            "<div class=\"mrow\">"
            "<button type=\"button\" class=\"btn\" id=\"mNo\">Отмена</button>"
            "<button type=\"button\" class=\"btn btn-acc\" id=\"mYes\">"
            "Применить</button>"
            "</div></div></div>";

    // Тост ошибок сети (role=status, живая область)
    html += "<div id=\"toast\" role=\"status\" aria-live=\"polite\"></div>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Нижняя панель управления. U65: единственный tablist - div вокруг
    // трех вкладок; nav - просто контейнер панели (aria-label без
    // роли). Стрелки/Home/End в JS; презентационная обертка ряда не
    // рвет связь tablist -> tab
    html += "<nav class=\"tabs\" id=\"tabs\" aria-label=\"Панель управления\">";
    html += "<div class=\"tabrow\" role=\"presentation\">";
    // Питание: первая кнопка панели, но НЕ вкладка (role=switch,
    // вне roving tabindex вкладок, клик панель не меняет - см. JS).
    // U66: состояние переключателя - aria-checked (как у остальных
    // тумблеров). Отличимость состояний: цвет (класс on - зеленый
    // --ok, без него - красный --err), иконка в обоих состояниях
    // чистая, без перечеркивания. U70: стартовые класс и
    // атрибут из cfg - кнопка не мигает красным при включенном
    // питании до первого poll
    const char* pwrCls = cfg.power ? "pwrbtn on" : "pwrbtn";
    const char* pwrChecked = cfg.power ? "true" : "false";
    html += "<button type=\"button\" class=\"";
    html += pwrCls;
    html += "\" id=\"pwr\" role=\"switch\" aria-checked=\"";
    html += pwrChecked;
    html += "\">"
            "<svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" "
            "stroke-width=\"2\" aria-hidden=\"true\">"
            "<path d=\"M18.36 6.64a9 9 0 1 1-12.73 0\"/>"
            "<path d=\"M12 2v10\"/></svg>"
            "<span>Питание</span></button>";
    // U65: tablist вокруг трех вкладок (кнопки роли tab)
    html += "<div class=\"tabtabs\" role=\"tablist\" aria-label=\"Разделы "
            "управления\">";
    html += "<button type=\"button\" class=\"tabbtn\" id=\"tab-eff\" "
            "role=\"tab\" aria-selected=\"true\" aria-controls=\"pane-eff\" "
            "data-i=\"0\">"
            "<svg viewBox=\"0 0 24 24\" fill=\"currentColor\" "
            "aria-hidden=\"true\">"
            "<path d=\"M12 2l2.2 7.8L22 12l-7.8 2.2L12 22l-2.2-7.8"
            "L2 12l7.8-2.2z\"/></svg>"
            "<span>Эффекты</span></button>";
    // U68: короткая подпись для узких панелей, полное имя - в
    // aria-label (усечение текста в CSS не режет смысл)
    html += "<button type=\"button\" class=\"tabbtn\" id=\"tab-auto\" "
            "role=\"tab\" aria-selected=\"false\" aria-controls=\"pane-auto\" "
            "data-i=\"1\" aria-label=\"Автоматизация\">"
            "<svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" "
            "stroke-width=\"2\" aria-hidden=\"true\">"
            "<circle cx=\"12\" cy=\"13\" r=\"8\"/>"
            "<path d=\"M12 9v4l2.5 2\"/><path d=\"M9 2h6\"/></svg>"
            "<span>Авто</span></button>";
    html += "<button type=\"button\" class=\"tabbtn\" id=\"tab-set\" "
            "role=\"tab\" aria-selected=\"false\" aria-controls=\"pane-set\" "
            "data-i=\"2\">"
            "<svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" "
            "stroke-width=\"2\" aria-hidden=\"true\">"
            "<path d=\"M4 7h9M17 7h3M4 17h3M11 17h9\"/>"
            "<circle cx=\"15\" cy=\"7\" r=\"2\"/>"
            "<circle cx=\"9\" cy=\"17\" r=\"2\"/></svg>"
            "<span>Настройки</span></button>";
    // U65: закрыть tablist вкладок, ряд и панель
    html += "</div></div></nav>";

    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Скрипты страницы: опрос состояния (2 с + сразу после действий),
    // оптимистичные переключатели с откатом при ошибке, слайдеры
    // с debounce, сетка эффектов, список сетей. Без фреймворков.
    // Жесткие связи с config.h: массив RUN повторяет EFF_NAMES
    // (порядок paletteArr из palettes.h), превью .p0-.p10 в PAGE_HEAD2
    // повторяют те же палитры, границы значений те же.
    html += "<script>\n";
    html += "(function(){\n";
    html += "\"use strict\";\n";
    html += "function $(id){return document.getElementById(id);}\n";
    // Русские подписи палитр по порядку paletteArr (palettes.h) для
    // карточек эффектов
    html += "var RUN=['Вечеринка','Радуга','Радуга полосами','Закат',"
            "'Сине-красная','Теплая','Холодная','Жаркая','Розовая',"
            "'Киберпанк','Красно-белая'];\n";
    html += "var NPAL=";
    html += ACTIVE_PALETTES;
    html += ",NEFF=";
    html += EFFECT_COUNT;
    html += ",NLED=";
    html += LED_MAX;
    html += ";\n";
    // Тост: единственная неблокирующая очередь сообщений
    html += "var toastT=0;\n";
    html += "function toast(msg,err){\n";
    html += " var t=$('toast');t.textContent=msg;\n";
    html += " t.className=err?'err show':'show';\n";
    html += " clearTimeout(toastT);\n";
    html += " toastT=setTimeout(function(){t.className='';},2600);\n";
    html += "}\n";
    // Отправка действия: val=..., busy-подсветка источника, тост при
    // ошибке сети, откат через errcb, немедленный опрос после ответа
    html += "var lastAct=0;\n";
    html += "function post(path,val,src,ok,errcb){\n";
    html += " lastAct=Date.now();\n";
    html += " if(src)src.classList.add('busy');\n";
    html += " fetch(path,{method:'POST',headers:{'Content-Type':"
            "'application/x-www-form-urlencoded'},"
            "body:'val='+encodeURIComponent(val)})\n";
    html += " .then(function(r){if(!r.ok)throw 0;return r.json();},"
            "function(){throw 0;})\n";
    html += " .then(function(j){\n";
    html += "  if(src)src.classList.remove('busy');\n";
    html += "  if(ok)ok(j);\n";
    html += "  poll();\n";
    html += " },function(){\n";
    html += "  if(src)src.classList.remove('busy');\n";
    html += "  if(errcb)errcb();\n";
    html += "  toast('Нет связи: изменение не применено',true);\n";
    html += "  poll();\n";
    html += " });\n";
    html += "}\n";
    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Сетка эффектов: карточки с превью-градиентом, бейдж варианта.
    // Карточки - прямые дети грида, ячеек-оберток больше нет
    html += "var cards=[];\n";
    html += "var eGrid=$('egrid');\n";
    html += "function mkPick(i){return function(){pickEff(i);};}\n";
    html += "for(var i=0;i<NEFF;i++){\n";
    html += " var p=i%NPAL,g=i<NPAL;\n";
    html += " var b=document.createElement('button');\n";
    html += " b.type='button';b.className='ecard';\n";
    html += " b.setAttribute('aria-pressed','false');\n";
    html += " b.setAttribute('aria-label',RUN[p]+(g?' (градиент)':"
            "' (шум)'));\n";
    html += " var pv=document.createElement('span');\n";
    html += " pv.className='prev p'+p;\n";
    html += " var bd=document.createElement('span');\n";
    html += " bd.className='bd2';bd.textContent=g?'Градиент':'Шум';\n";
    html += " var nm=document.createElement('span');\n";
    html += " nm.className='nm';nm.textContent=RUN[p];\n";
    html += " b.appendChild(pv);b.appendChild(bd);b.appendChild(nm);\n";
    html += " b.addEventListener('click',mkPick(i));\n";
    html += " eGrid.appendChild(b);cards.push(b);\n";
    html += "}\n";
    // Панель параметров активного эффекта: один блок на страницу,
    // статичный последний ребенок грида (DOM-переноса нет). До первого
    // markEff скрыта (класс open не стоит, display:none)
    // U62: #epname - live-область (aria-live): анонс смены эффекта
    // скринридером. Анонс только при реальной смене - markEff
    // идемпотентен, перезаписи текста без смены нет
    html += "var epanel=document.createElement('div');\n";
    html += "epanel.className='epanel';\n";
    html += "epanel.innerHTML=\n";
    html += " '<div class=\"ehead\"><span class=\"enm\" id=\"epname\" "
            "aria-live=\"polite\"></span>'+\n";
    html += " '<button type=\"button\" class=\"estar\" id=\"epfav\" "
            "aria-pressed=\"false\" aria-label=\"Избранный эффект "
            "(участвует в автосмене)\">'\n";
    html += " +'<svg viewBox=\"0 0 24 24\" fill=\"currentColor\" "
            "aria-hidden=\"true\">'\n";
    html += " +'<path d=\"M12 2l2.9 6.6 7.1.6-5.4 4.7 1.6 7-6.2-3.7"
            "-6.2 3.7 1.6-7L2 9.2l7.1-.6z\"/></svg>"
            "</button></div>'+\n";
    html += " '<label class=\"lr\" for=\"epscale\"><span>Масштаб</span>"
            "<span class=\"val\" id=\"epscale_v\">-</span></label>'+\n";
    html += " '<input type=\"range\" id=\"epscale\" min=\"0\" "
            "max=\"255\" value=\"50\" aria-label=\"Масштаб эффекта\">'+\n";
    html += " '<label class=\"lr\" for=\"epspeed\"><span>Скорость "
            "(128 - стоп)</span>"
            "<span class=\"val\" id=\"epspeed_v\">-</span></label>'+\n";
    html += " '<input type=\"range\" id=\"epspeed\" min=\"0\" "
            "max=\"255\" value=\"150\" aria-label=\"Скорость "
            "эффекта\">';\n";
    html += "eGrid.appendChild(epanel);\n";
    html += "var lastEff=-1;\n";
    // U57: число колонок грида - из matchMedia по единому порогу
    // GRID_1COL_MAX (config.h), без чтения computed style: позиция
    // панели пересчитывается и при смене эффекта, и при смене
    // раскладки (подписка на change ниже)
    html += "var eMq=window.matchMedia('(max-width:";
    html += GRID_1COL_MAX;
    html += "px)');\n";
    html += "function gridCols(){return eMq.matches?1:2;}\n";
    html += "function positionEpanel(){\n";
    html += " if(lastEff<0)return;\n";
    html += " var r=String(Math.floor(lastEff/gridCols())+2);\n";
    html += " if(epanel.style.gridRow!==r)epanel.style.gridRow=r;\n";
    html += "}\n";
    html += "if(eMq.addEventListener)eMq.addEventListener('change',"
            "positionEpanel);else if(eMq.addListener)eMq.addListener"
            "(positionEpanel);\n";
    html += "function markEff(i){\n";
    // Q16: guard от неверного индекса из applyState; Number.isInteger
    // отсекает null/NaN, которые проходили сравнение с нулем
    html += " if(!(Number.isInteger(i)&&i>=0&&i<cards.length))return;\n";
    // U51: идемпотентность - без смены эффекта атрибуты, live-область
    // и позицию панели не перезаписываем (опрос идет каждые 2 с)
    html += " if(i===lastEff)return;\n";
    html += " lastEff=i;\n";
    html += " for(var k=0;k<cards.length;k++){\n";
    html += "  cards[k].setAttribute('aria-pressed',k===i?'true':'false');\n";
    // U60: кольцо выбора - класс on; дублирование с aria-pressed
    // осознанное (рамка - состояние, кольцо - класс)
    html += "  cards[k].classList.toggle('on',k===i);\n";
    html += " }\n";
    html += " var full=RUN[i%NPAL]+(i<NPAL?' - градиент':' - шум');\n";
    html += " $('epname').textContent=full;\n";
    // U46: aria-label контролов панели с полным именем эффекта
    html += " $('epfav').setAttribute('aria-label','Избранный: '+full);\n";
    html += " $('epscale').setAttribute('aria-label','Масштаб: '+full);\n";
    html += " $('epspeed').setAttribute('aria-label','Скорость: '+full);\n";
    // U59: панель - полная строка грида сразу под рядом активной
    // карточки (авто-placement карточек перепрыгнет занятую строку).
    // Панель статична в DOM после карточек: переноса нет, фокус и
    // захват слайдера не сбрасываются; порядок Tab идет по DOM, а не
    // по визуальному ряду - осознанное решение
    html += " positionEpanel();\n";
    html += " epanel.classList.add('open');\n";
    html += "}\n";
    // U58: начальная позиция с серверным эффектом - панель открыта и
    // спозиционирована сразу, до первого poll, без скачка при открытии
    html += "markEff(";
    html += curEff;
    html += ");\n";
    html += "function setFav(v){\n";
    html += " $('epfav').setAttribute('aria-pressed',v?'true':'false');\n";
    html += "}\n";
    html += "function setSw(e,v){\n";
    html += " e.setAttribute('aria-checked',v?'true':'false');\n";
    html += "}\n";
    // U66: состояние питания - aria-checked (раньше aria-pressed,
    // рассинхрон с role=switch)
    html += "function setPwr(v){\n";
    html += " var e=$('pwr');\n";
    html += " e.setAttribute('aria-checked',v?'true':'false');\n";
    html += " e.classList.toggle('on',!!v);\n";
    html += "}\n";
    // U1: настоящая блокировка при активной калибровке - disabled на
    // всех button/input внутри .lock-карточек + inert (где поддерживается),
    // CSS pointer-events:none остается fallback. Кнопка питания в футере
    // вне .lock-карточек - гасим отдельным элементом
    html += "function setLock(on){\n";
    html += " $('pwr').disabled=on;\n";
    html += " var ls=document.querySelectorAll('.lock');\n";
    html += " for(var k=0;k<ls.length;k++){\n";
    html += "  var e=ls[k],tg=e.tagName;\n";
    html += "  if(tg==='BUTTON'||tg==='INPUT'){e.disabled=on;continue;}\n";
    html += "  if('inert' in e)e.inert=on;\n";
    html += "  var cs=e.querySelectorAll('button,input');\n";
    html += "  for(var q=0;q<cs.length;q++)cs[q].disabled=on;\n";
    html += " }\n";
    html += "}\n";
    // Ответ /api/effect: параметры нового эффекта
    html += "function effReply(r){\n";
    html += " if(!r||r.status!=='ok')return;\n";
    html += " sSl.el.value=r.scale;sSl.upd();\n";
    html += " vSl.el.value=r.speed;vSl.upd();\n";
    html += " setFav(!!r.fav);\n";
    html += " if(r.effect>=0&&r.effect<cards.length)markEff(r.effect);\n";
    html += "}\n";
    html += "function pickEff(i){\n";
    html += " if(cards[i].getAttribute('aria-pressed')==='true')return;\n";
    html += " markEff(i);\n";
    html += " post('/api/effect',i,cards[i],effReply);\n";
    html += "}\n";
    // Слайдеры: мгновенный отклик, отправка с debounce 220 мс,
    // отпускание (change) отправляет сразу
    html += "function bindSlider(id,path,valId,fmt){\n";
    html += " var e=$(id),lab=$(valId),t=0;\n";
    html += " function upd(){\n";
    html += "  var mn=+e.min,mx=+e.max,v=+e.value;\n";
    html += "  e.style.setProperty('--f',((v-mn)*100/(mx-mn)).toFixed(1)"
            "+'%');\n";
    html += "  if(lab)lab.textContent=fmt(v);\n";
    html += " }\n";
    html += " function send(){clearTimeout(t);post(path,e.value);}\n";
    html += " e.addEventListener('input',function(){\n";
    html += "  upd();clearTimeout(t);t=setTimeout(send,220);\n";
    html += " });\n";
    html += " e.addEventListener('change',send);\n";
    html += " upd();\n";
    html += " return {el:e,upd:upd};\n";
    html += "}\n";
    html += "var bSl=bindSlider('bright','/api/bright','bright_v',"
            "function(v){return Math.round(v*100/255)+'%';});\n";
    html += "var sSl=bindSlider('epscale','/api/scale','epscale_v',"
            "function(v){return String(v);});\n";
    html += "var vSl=bindSlider('epspeed','/api/speed','epspeed_v',"
            "function(v){return String(v);});\n";
    // Числовые поля: отправка по change (сверка с сервером - опросом)
    html += "function bindNum(id,path){\n";
    html += " var e=$(id);\n";
    html += " e.addEventListener('change',function(){post(path,e.value);});\n";
    html += " return e;\n";
    html += "}\n";
    html += "var perEl=bindNum('period','/api/period');\n";
    html += "var offEl=bindNum('offtmr','/api/offtimer');\n";
    html += "var ledEl=$('ledam');\n";
    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Переключатели: оптимистичное переключение, откат при ошибке
    html += "function bindSw(id,path){\n";
    html += " var e=$(id);\n";
    html += " e.addEventListener('click',function(){\n";
    html += "  var nv=e.getAttribute('aria-checked')!=='true';\n";
    html += "  setSw(e,nv);\n";
    html += "  post(path,nv?1:0,e,null,function(){setSw(e,!nv);});\n";
    html += " });\n";
    html += "}\n";
    html += "bindSw('auto','/api/autoch');\n";
    html += "bindSw('rnd','/api/rndch');\n";
    html += "bindSw('sleep','/api/turnoff');\n";
    // Питание (кнопка в футере): оптимистично, откат при ошибке
    html += "$('pwr').addEventListener('click',function(){\n";
    html += " var nv=$('pwr').getAttribute('aria-checked')!=='true';\n";
    html += " setPwr(nv);\n";
    html += " post('/api/power',nv?1:0,$('pwr'),null,function(){"
            "setPwr(!nv);});\n";
    html += "});\n";
    // Всего избранных из последнего опроса (политика "минимум одна
    // звезда"); до первого poll консервативно 1
    html += "var sFavTotal=1;\n";
    html += "$('epfav').addEventListener('click',function(){\n";
    html += " var nv=$('epfav').getAttribute('aria-pressed')!=='true';\n";
    // снятие последней звезды не отправляем вовсе: сервер бы отказал,
    // клиенту достаточно тоста
    html += " if(!nv&&sFavTotal<=1){\n";
    html += "  toast('Нельзя выбрать меньше 1 эффекта',true);\n";
    html += "  return;\n";
    html += " }\n";
    html += " setFav(nv);\n";
    // U71: локальный счетчик избранного меняется сразу, не дожидаясь
    // poll; оба отката (серверный отказ в ok-ветке, обрыв сети в
    // err-ветке) возвращают его назад, иначе морда сама себя запирала
    // бы на снятии
    html += " sFavTotal+=nv?1:-1;\n";
    // серверный отказ (гонка двух клиентов, HA): откат + тост reason
    html += " post('/api/fav',nv?1:0,$('epfav'),function(j){\n";
    html += "  if(j&&j.status&&j.status!=='ok'){\n";
    html += "   setFav(!nv);\n";
    html += "   sFavTotal+=nv?-1:1;\n";
    html += "   toast(j.reason?j.reason:'Не применено',true);\n";
    html += "  }\n";
    html += " },function(){setFav(!nv);sFavTotal+=nv?-1:1;});\n";
    html += "});\n";
    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Число диодов: валидация (Number: parseInt принял бы 1e2 как 1)
    // + inline-модал подтверждения
    html += "var ledPend=0,mback=$('mback');\n";
    // U28: открытый модал уводит панели вкладок и саму вкладочную панель
    // из табуляции (inert, тот же прием что в setLock), Tab не уходит
    // за спину модала; снимается при закрытии
    html += "function setModalInert(on){\n";
    html += " var ids=['pane-eff','pane-auto','pane-set','tabs'];\n";
    html += " for(var k=0;k<ids.length;k++){\n";
    html += "  var e=$(ids[k]);\n";
    html += "  if('inert' in e)e.inert=on;\n";
    html += " }\n";
    html += "}\n";
    html += "function mClose(){mback.classList.remove('open');"
            "setModalInert(false);}\n";
    html += "$('ledamBtn').addEventListener('click',function(){\n";
    html += " var v=Number(ledEl.value);\n";
    html += " if(!Number.isInteger(v)||v<1||v>NLED){\n";
    html += "  toast('Число диодов: от 1 до '+NLED,true);\n";
    html += "  ledEl.focus();return;\n";
    html += " }\n";
    html += " ledPend=v;\n";
    html += " $('mtext').textContent='Сменить число диодов на '+v+\n";
    html += "  '? Лента будет перезапущена.';\n";
    html += " mback.classList.add('open');setModalInert(true);\n";
    html += " $('mNo').focus();\n";
    html += "});\n";
    html += "$('mNo').addEventListener('click',mClose);\n";
    html += "mback.addEventListener('click',function(ev){\n";
    html += " if(ev.target===mback)mClose();\n";
    html += "});\n";
    html += "document.addEventListener('keydown',function(ev){\n";
    html += " if(ev.key==='Escape'&&mback.classList.contains('open'))"
            "mClose();\n";
    html += "});\n";
    html += "$('mYes').addEventListener('click',function(){\n";
    html += " var v=ledPend;mClose();\n";
    html += " if(v)post('/api/ledam',v,$('ledamBtn'));\n";
    html += "});\n";
    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Скан сетей: список с уровнем сигнала, выбор подставляет SSID
    // в ручной ввод (поле-источник для /save)
    html += "var scanTries=0,scanData=null;\n";
    html += "var LOCK='<svg class=\"lockic\" viewBox=\"0 0 24 24\" "
            "fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\">"
            "<rect x=\"5\" y=\"11\" width=\"14\" height=\"9\" rx=\"2\"/>"
            "<path d=\"M8 11V7a4 4 0 0 1 8 0v4\"/></svg>';\n";
    html += "function sigLvl(r){\n";
    html += " return r>=-55?4:(r>=-67?3:(r>=-80?2:1));\n";
    html += "}\n";
    html += "function markCur(box,btn){\n";
    html += " var bs=box.children;\n";
    html += " for(var k=0;k<bs.length;k++)bs[k].classList.remove('cur');\n";
    html += " if(btn)btn.classList.add('cur');\n";
    html += "}\n";
    html += "function renderNets(){\n";
    html += " var box=$('nets');box.innerHTML='';\n";
    html += " if(!scanData)return;\n";
    html += " var cur=$('ssidm').value;\n";
    html += " for(var i=0;i<scanData.networks.length;i++){\n";
    html += "  (function(n){\n";
    html += "   var b=document.createElement('button');\n";
    html += "   b.type='button';b.className='net';\n";
    html += "   var s=document.createElement('span');\n";
    html += "   s.className='ssidn';s.textContent=n.ssid;\n";
    html += "   b.appendChild(s);\n";
    html += "   if(n.secure){\n";
    html += "    var lk=document.createElement('span');\n";
    html += "    lk.innerHTML=LOCK;b.appendChild(lk);\n";
    html += "   }\n";
    html += "   var w=document.createElement('span');w.className='bars';\n";
    html += "   var lv=sigLvl(n.rssi);\n";
    html += "   for(var k=1;k<=4;k++){\n";
    html += "    var bar=document.createElement('i');\n";
    html += "    if(k<=lv)bar.className='on';\n";
    html += "    w.appendChild(bar);\n";
    html += "   }\n";
    html += "   b.appendChild(w);\n";
    html += "   var d=document.createElement('span');\n";
    html += "   d.className='nsig';d.textContent=n.rssi+' dBm';\n";
    html += "   b.appendChild(d);\n";
    html += "   if(n.ssid===cur)markCur(box,b);\n";
    html += "   b.addEventListener('click',function(){\n";
    html += "    $('ssidm').value=n.ssid;markCur(box,b);\n";
    html += "   });\n";
    html += "   box.appendChild(b);\n";
    html += "  })(scanData.networks[i]);\n";
    html += " }\n";
    html += "}\n";
    html += "function loadNets(rescan){\n";
    html += " if(rescan){\n";
    html += "  scanTries=0;\n";
    html += "  $('scanst').textContent='Идет поиск сетей...';\n";
    html += " }\n";
    html += " fetch(rescan?'/scan?rescan=1':'/scan')\n";
    // A14: ответ может быть и отказом fetch (null), и не-JSON мусором -
    // оба случая попадают в общую ветку повтора, статус не висит
    html += " .then(function(r){return r.text();},function(){return null;})\n";
    html += " .then(function(t){\n";
    html += "  var d=null;\n";
    html += "  if(t){try{d=JSON.parse(t);}catch(e){}}\n";
    html += "  if(!d||d.status!=='ok'){\n";
    html += "   if(++scanTries<30){\n";
    html += "    setTimeout(function(){loadNets(false);},1000);\n";
    html += "    return;\n";
    html += "   }\n";
    html += "   $('scanst').textContent='Поиск не удался. Нажмите кнопку "
            "\"Поиск сетей\" еще раз.';\n";
    html += "   return;\n";
    html += "  }\n";
    html += "  scanTries=0;scanData=d;\n";
    html += "  $('scanst').textContent='Найдено сетей: '+d.networks.length+\n";
    html += "   '. Выберите сеть из списка или введите имя вручную.';\n";
    html += "  renderNets();\n";
    html += " });\n";
    html += "}\n";
    html += "$('scanBtn').addEventListener('click',function(){\n";
    html += " loadNets(true);\n";
    html += "});\n";
    // Поле файла: нативный input скрыт, диалог открывает кнопка.
    // Имя выбранного файла - в .fwname (усечение длинных делает CSS);
    // cancel читает фактическое files[0], а не доверяет семантике
    // события в разных браузерах: подпись всегда соответствует input
    html += "$('fwpick').addEventListener('click',function(){\n";
    html += " $('fwfile').click();\n";
    html += "});\n";
    html += "function fwName(f){\n";
    html += " var el=$('fwname');\n";
    html += " el.textContent=f?f.name:'Файл не выбран';\n";
    html += " el.classList.toggle('set',!!f);\n";
    html += "}\n";
    html += "$('fwfile').addEventListener('change',function(){\n";
    html += " fwName(this.files[0]);\n";
    html += "});\n";
    html += "$('fwfile').addEventListener('cancel',function(){\n";
    html += " fwName(this.files[0]);\n";
    html += "});\n";
    // Обновление прошивки: XHR вместо fetch (прогресс аплоада доступен
    // только в xhr.upload.onprogress), multipart POST /update с полем
    // "firmware". По ответу ok - ожидание НОВОЙ прошивки опросом
    // /api/state (reload только при uptime меньше зафиксированного,
    // см. U77 ниже); ошибки - тост, опрос состояния останавливается
    // на время загрузки
    // U77: uptime из последнего applyState - опорная точка опроса
    // готовности после OTA (fwbtn onload сравнивает с ней)
    html += "var lastUp=Number.MAX_SAFE_INTEGER;\n";
    html += "var fwBusy=false,pollT=0;\n";
    html += "$('fwbtn').addEventListener('click',function(){\n";
    html += " if(fwBusy)return;\n";
    html += " var f=$('fwfile').files[0];\n";
    html += " if(!f){toast('Сначала выберите файл .bin',true);return;}\n";
    html += " fwBusy=true;\n";
    html += " clearInterval(pollT);\n";
    html += " $('fwbtn').classList.add('busy');\n";
    html += " $('fwbar').classList.add('on');\n";
    html += " $('fwfill').style.width='0%';\n";
    html += " var fd=new FormData();\n";
    html += " fd.append('firmware',f,f.name);\n";
    html += " var x=new XMLHttpRequest();\n";
    html += " x.open('POST','/update');\n";
    html += " x.upload.onprogress=function(ev){\n";
    html += "  if(!ev.lengthComputable)return;\n";
    html += "  var p=Math.round(ev.loaded*100/ev.total);\n";
    html += "  $('fwfill').style.width=p+'%';\n";
    html += "  $('fwst').textContent='Загрузка: '+p+'%';\n";
    html += " };\n";
    html += " x.onload=function(){\n";
    html += "  var j=null;\n";
    html += "  try{j=JSON.parse(x.responseText);}catch(e){}\n";
    html += "  if(x.status===200&&j&&j.status==='ok'){\n";
    html += "   $('fwfill').style.width='100%';\n";
    // U77: ответ ok еще не значит, что плата перезагрузилась: до
    // OTA_REBOOT_DELAY_MS запросы обслуживает СТАРАЯ прошивка, и
    // прежняя логика ("первый успешный ответ -> reload") прыгала на
    // устаревшую морду. Теперь готовность определяется по uptime:
    // до загрузки фиксируем up0 (последний опрос), а reload делаем
    // только когда /api/state ответит uptime меньше up0 - так может
    // ответить только НОВАЯ прошивка после ребута. Ответы старой
    // (uptime >= up0) и ошибки опроса глотаем, интервал живет;
    // после 30 попыток - принудительный reload.
    html += "   $('fwst').textContent='Перезагрузка...';\n";
    html += "   var up0=lastUp,n=0;\n";
    html += "   var t=setInterval(function(){\n";
    html += "    n++;\n";
    html += "    if(n>30){\n";
    html += "     clearInterval(t);\n";
    html += "     location.reload();\n";
    html += "     return;\n";
    html += "    }\n";
    html += "    fetch('/api/state').then(function(r){"
            "return r.json();})\n";
    html += "    .then(function(s){\n";
    html += "     if(s&&typeof s.uptime==='number'&&s.uptime<up0){\n";
    html += "      clearInterval(t);\n";
    html += "      location.reload();\n";
    html += "     }\n";
    html += "    }).catch(function(){});\n";
    html += "   },1000);\n";
    html += "   return;\n";
    html += "  }\n";
    html += "  fwErr(j&&j.reason?j.reason:'Обновление не удалось');\n";
    html += " };\n";
    html += " x.onerror=function(){\n";
    html += "  fwErr('Нет связи: загрузка прервана');\n";
    html += " };\n";
    html += " x.send(fd);\n";
    // ошибка аплоада: устройство живо на прежней прошивке, морда
    // возвращается к опросу состояния
    html += " function fwErr(msg){\n";
    html += "  fwBusy=false;\n";
    html += "  $('fwbtn').classList.remove('busy');\n";
    html += "  $('fwbar').classList.remove('on');\n";
    html += "  $('fwfill').style.width='0%';\n";
    html += "  $('fwst').textContent='Не обновлено: устройство работает "
             "с прежней прошивкой.';\n";
    html += "  toast(msg,true);\n";
    html += "  pollT=setInterval(poll,2000);\n";
    html += "  poll();\n";
    html += " }\n";
    html += "});\n";
    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Опрос состояния: 2 с; поля под редактированием не затираются,
    // тумблеры не перезаписываются 1 с после действия (окно оптимизма)
    html += "function fmtUp(s){\n";
    html += " var d=Math.floor(s/86400),h=Math.floor((s%86400)/3600),\n";
    html += "     m=Math.floor((s%3600)/60),x=s%60,o=[];\n";
    html += " if(d)o.push(d+' д');\n";
    html += " if(h)o.push(h+' ч');\n";
    html += " if(m)o.push(m+' мин');\n";
    html += " o.push(x+' с');\n";
    html += " return o.join(' ');\n";
    html += "}\n";
    html += "var MTXT={connected:'подключен',connecting:'подключение...',"
            "error:'ошибка, повтор...',not_configured:'не настроен'};\n";
    html += "function applyState(s){\n";
    // U77: uptime последнего опроса запоминаем глобально - fw-аплоад
    // берет его как точку отсчета готовности новой прошивки
    html += " if(typeof s.uptime==='number')lastUp=s.uptime;\n";
    html += " var act=(Date.now()-lastAct)<1000;\n";
    html += " if(!act){\n";
    html += "  setPwr(!!s.power);\n";
    html += "  markEff(s.effect);\n";
    html += "  setFav(!!s.fav);\n";
    html += "  sFavTotal=(typeof s.favTotal==='number')?s.favTotal:1;\n";
    html += "  setSw($('auto'),!!s.autoCh);\n";
    html += "  setSw($('rnd'),!!s.rndCh);\n";
    html += "  setSw($('sleep'),!!s.turnOff);\n";
    html += " }\n";
    html += " if(document.activeElement!==bSl.el){bSl.el.value=s.bright;}\n";
    html += " bSl.upd();\n";
    html += " if(document.activeElement!==sSl.el){sSl.el.value=s.scale;}\n";
    html += " sSl.upd();\n";
    html += " if(document.activeElement!==vSl.el){vSl.el.value=s.speed;}\n";
    html += " vSl.upd();\n";
    html += " if(document.activeElement!==perEl){perEl.value=s.prdCh;}\n";
    html += " if(document.activeElement!==offEl){offEl.value=s.offTmr;}\n";
    html += " if(document.activeElement!==ledEl){ledEl.value=s.ledAm;}\n";
    html += " $('ledam_v').textContent=s.ledAm;\n";
    html += " $('st_net').textContent=s.ssid?s.ssid:'(точка доступа ";
    html += AP_SSID;
    html += ")';\n";
    html += " $('st_ip').textContent=s.ip?'IP: '+s.ip:'подключение...';\n";
    html += " $('st_up').textContent=fmtUp(s.uptime);\n";
    // температура кристалла: null или нечисло (сенсор не читается) -
    // прочерк, число - один знак после точки
    html += " $('st_temp').textContent=(typeof s.temp==='number'&&"
            "isFinite(s.temp))?s.temp.toFixed(1)+'°C':'-';\n";
    html += " $('st_mqtt').textContent=MTXT[s.mqtt]||s.mqtt;\n";
    html += " $('mqttDot').className='dot '+(s.mqtt==='connected'?"
            "'dot-ok':(s.mqtt==='error'?'dot-err':"
            "(s.mqtt==='connecting'?'dot-wrn':'dot')));\n";
    html += " $('st_calib').textContent='Карта: '+(s.active?"
            "'идет калибровка':(s.calib?'записана':'линейный режим'));\n";
    html += " document.body.classList.toggle('calib',!!s.active);\n";
    html += " setLock(!!s.active);\n";
    html += " if(s.active&&mback.classList.contains('open'))mClose();\n";
    html += " var cl=$('caliblink');\n";
    html += " if(cl)cl.href='https://'+location.hostname+'/';\n";
    html += "}\n";
    html += "var liveDot=$('liveDot'),ipChip=$('ipchip'),srIp=$('sr_ip');\n";
    // U25: отказ опроса - рамка ошибки на чипе IP + скрытый текст
    // для скринридера; пульс точки (liveDot) остается как был
    html += "function poll(){\n";
    html += " fetch('/api/state')\n";
    html += " .then(function(r){return r.json();},function(){throw 0;})\n";
    html += " .then(function(s){\n";
    html += "   liveDot.className='dot dot-live';\n";
    html += "   ipChip.classList.remove('err');srIp.textContent='';\n";
    html += "   applyState(s);},\n";
    html += "  function(){\n";
    html += "   liveDot.className='dot dot-err';\n";
    html += "   ipChip.classList.add('err');srIp.textContent='нет связи';});\n";
    html += "}\n";
    if (html.length() >= WEB_PAGE_CHUNK) flush();
    // Вкладки: нижняя навигация, roving tabindex (стрелки/Home/End),
    // активная запоминается в localStorage. WiFi-скан - только по
    // кнопке "Поиск сетей": открытие вкладки Настройки сеть не трогает
    html += "var PANES=['pane-eff','pane-auto','pane-set'];\n";
    html += "var tabBtns=document.querySelectorAll('.tabs [role=tab]');\n";
    html += "var curTab=0;\n";
    html += "function showTab(i,focus){\n";
    html += " curTab=i;\n";
    html += " for(var k=0;k<tabBtns.length;k++){\n";
    html += "  var on=k===i;\n";
    html += "  tabBtns[k].setAttribute('aria-selected',on?'true':'false');\n";
    html += "  tabBtns[k].tabIndex=on?0:-1;\n";
    html += "  $(PANES[k]).classList.toggle('on',on);\n";
    html += " }\n";
    html += " try{localStorage.setItem('gt-tab',String(i));}catch(e){}\n";
    html += " if(focus)tabBtns[i].focus();\n";
    html += "}\n";
    // U26: фокус на заголовок активной панели (tabindex=-1 в разметке)
    html += "function focusPane(){\n";
    html += " var h=$(PANES[curTab]).querySelector('h2');\n";
    html += " if(h)h.focus();\n";
    html += "}\n";
    html += "$('tabs').addEventListener('click',function(ev){\n";
    html += " var t=ev.target.closest('[role=tab]');\n";
    html += " if(!t)return;\n";
    html += " var i=Number(t.getAttribute('data-i'));\n";
    html += " if(i!==curTab)showTab(i);\n";
    html += "});\n";
    html += "$('tabs').addEventListener('keydown',function(ev){\n";
    // кнопка питания - не вкладка: стрелки вкладок на ней не работают
    html += " if(!ev.target.closest('[role=tab]'))return;\n";
    html += " var k=ev.key,n=-1;\n";
    html += " if(k==='ArrowRight')n=(curTab+1)%3;\n";
    html += " else if(k==='ArrowLeft')n=(curTab+2)%3;\n";
    html += " else if(k==='Home')n=0;\n";
    html += " else if(k==='End')n=2;\n";
    // U26: Enter на активной вкладке и стрелка вниз уводят фокус
    // на заголовок панели (клик по активной и так ничего не делает)
    html += " else if(k==='ArrowDown'){ev.preventDefault();"
            "focusPane();return;}\n";
    html += " else if(k==='Enter'){ev.preventDefault();"
            "focusPane();return;}\n";
    html += " if(n<0)return;\n";
    html += " ev.preventDefault();\n";
    html += " showTab(n,true);\n";
    html += "});\n";
    html += "var savedTab=0;\n";
    html += "try{savedTab=Number(localStorage.getItem('gt-tab'));}"
    "catch(e){}\n";
    html += "if(!Number.isInteger(savedTab)||savedTab<0||savedTab>2)\n";
    html += " savedTab=0;\n";
    html += "showTab(savedTab);\n";
    // опрос состояния: хэндл хранится в pollT (fw-аплоад его
    // останавливает на время загрузки)
    html += "pollT=setInterval(poll,2000);\n";
    html += "poll();\n";
    html += "})();\n";
    html += "</script>";

    html += PAGE_TAIL;
    // Страховка от обрезанной страницы (heap кончился при сборке).
    // Отправленные куски уже не отозвать: обрыв ловим на последнем куске
    // и закрываем chunked штатно - браузер покажет обрыв вместо
    // зависшего соединения, причина - в логе
    if (!html.endsWith("</html>")) {
        Serial.printf("[net] страница обрезана: len=%u, maxBlock=%u\n",
                      (unsigned)html.length(),
                      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        flush();
        server_.chunkResponseEnd();
        return String();
    }
    flush();
    server_.chunkResponseEnd();
    return String();
}

// Страница подтверждения сохранения WiFi. liveConnect=true - сохранение
// из портала: креды применяются живьем, без ребута (ветка handleSave);
// false - сохранение из работающей сети, устройство перезагрузится
String Net::buildSavedPage(bool liveConnect) const {
    String html;
    html.reserve(512);
    html += PAGE_HEAD;
    // U61: терминатор head явно, без PAGE_HEAD2 (стили эффектов здесь
    // не нужны), но <style> обязан закрываться
    html += PAGE_HEAD_END;
    html += "<div class=\"card\"><p>Настройки сохранены.</p>";
    if (liveConnect) {
        html += "<p>Устройство сейчас пробует подключиться к сети, без ";
        html += "перезагрузки. После успеха точка ";
        html += AP_SSID;
        html += " погаснет через несколько секунд, и эта страница потеряет ";
        html += "устройство: телефон сам вернется в домашнюю сеть. ";
        html += "Откройте морду заново по имени http://";
        html += MDNS_HOSTNAME;
        html += ".local (на ПК) или по IP-адресу устройства из списка ";
        html += "клиентов роутера. Если подключиться не удастся, точка ";
        html += "откроется снова (страница http://192.168.4.1).</p></div>";
    } else {
        html += "<p>Через пару секунд устройство перезагрузится и попробует ";
        html += "подключиться к сети. Если подключение не удастся, снова откроется ";
        html += "точка ";
        html += AP_SSID;
        html += " (страница http://192.168.4.1).</p></div>";
    }
    html += PAGE_TAIL;
    return html;
}

String Net::buildErrorPage(const String& message) const {
    String html;
    html.reserve(512);
    html += PAGE_HEAD;
    // U61: терминатор head явно (см. buildSavedPage)
    html += PAGE_HEAD_END;
    html += "<div class=\"card\"><p>Не сохранено: ";
    html += escapeHtml(message);
    html += "</p><p><a href=\"/\">Вернуться к настройкам</a></p></div>";
    html += PAGE_TAIL;
    return html;
}

// ----------------------------------------------------------------------------
// Обработчики сохранения
// ----------------------------------------------------------------------------

void Net::handleSave() {
    // Единственное поле-источник имени сети - ручной ввод; JS страницы
    // синхронизирует его с выбором из списка
    String ssid = server_.arg("ssid_manual");
    if (ssid.length() == 0) {
        ssid = server_.arg("ssid");
    }
    // SSID не обрезаем по краям: пробелы в имени сети легальны
    const String pass = server_.arg("pass");

    if (ssid.length() < 1 || ssid.length() > SSID_MAX_LEN) {
        server_.send(400, "text/html; charset=utf-8",
                     buildErrorPage("имя сети должно быть от 1 до 32 символов "
                                    "(считая пробелы)."));
        return;
    }
    // Пустой пароль при том же сохраненном SSID означает "не менять пароль";
    // при новом SSID пустой пароль задает открытую сеть
    char savedSsid[SSID_MAX_LEN + 1];
    char savedPass[WIFI_PASS_MAX_LEN + 1];
    const bool hadWifi = settings::loadWifi(savedSsid, sizeof(savedSsid), savedPass,
                                           sizeof(savedPass));
    String passValue = pass;
    if (passValue.length() == 0 && hadWifi && ssid == savedSsid) {
        passValue = savedPass;
    }
    if (passValue.length() != 0 &&
        (passValue.length() < 8 || passValue.length() > WIFI_PASS_MAX_LEN)) {
        server_.send(400, "text/html; charset=utf-8",
                     buildErrorPage("пароль WPA должен быть от 8 до 64 символов. "
                                    "Для открытой сети оставьте поле пустым."));
        return;
    }

    // A7: при отказе записи NVS - ошибка БЕЗ планирования ребута:
    // иначе морда "сохранено" + ребут вернул бы пользователя в тот же AP
    // со старыми кредами без объяснения
    if (!settings::saveWifi(ssid.c_str(), passValue.c_str())) {
        server_.send(500, "text/html; charset=utf-8",
                     buildErrorPage("не удалось записать настройки WiFi в "
                                    "память (NVS). Попробуйте еще раз."));
        return;
    }

    // Сохранение из портала - живое подключение БЕЗ ребута: STA-окно в
    // AP_STA, точка гаснет через WIFI_PORTAL_GRACE_MS после успеха -
    // страница телефона успевает опросить /api/state, узнать новый IP и
    // уйти за устройством (Android <имя>.local не резолвит)
    if (wifi::inPortal()) {
        wifi::portalTrySta();
        Serial.println("[net] настройки WiFi сохранены, живое подключение");
        server_.send(200, "text/html; charset=utf-8", buildSavedPage(true));
        return;
    }

    // Из работающей сети - отложенная перезагрузка: клиент успевает
    // получить страницу
    savePendingReboot_ = true;
    rebootAtMs_ = millis() + WEB_SAVE_REBOOT_DELAY_MS;

    Serial.println("[net] настройки WiFi сохранены из веб-морды");
    server_.send(200, "text/html; charset=utf-8", buildSavedPage(false));
}

void Net::handleMqttSave() {
    String host = server_.arg("mqtt_host");
    host.trim();
    String port = server_.arg("mqtt_port");
    port.trim();
    const String user = server_.arg("mqtt_user");
    const String pass = server_.arg("mqtt_pass");

    // Хост: пусто или печатаемые ASCII без пробелов (IP или имя)
    if (host.length() > MQTT_HOST_LEN) {
        server_.send(400, "text/html; charset=utf-8",
                     buildErrorPage("хост длиннее 64 символов."));
        return;
    }
    for (size_t i = 0; i < host.length(); ++i) {
        const char c = host.charAt(i);
        if (c < '!' || c > '~') {
            server_.send(400, "text/html; charset=utf-8",
                         buildErrorPage("в имени хоста допустимы только печатаемые "
                                        "символы без пробелов."));
            return;
        }
    }

    // Порт: только цифры, целое 1..65535
    long portValue = 0;
    bool portOk = (port.length() > 0 && port.length() <= WEB_ARG_MAX_DIGITS);
    if (portOk) {
        for (size_t i = 0; i < port.length(); ++i) {
            const char c = port.charAt(i);
            if (c < '0' || c > '9') {
                portOk = false;
                break;
            }
            portValue = portValue * 10 + (c - '0');
        }
    }
    if (!portOk || portValue < 1 || portValue > 65535) {
        server_.send(400, "text/html; charset=utf-8",
                     buildErrorPage("порт - целое число от 1 до 65535."));
        return;
    }

    if (user.length() > MQTT_USER_LEN) {
        server_.send(400, "text/html; charset=utf-8",
                     buildErrorPage("пользователь длиннее 32 символов."));
        return;
    }
    if (pass.length() > MQTT_PASS_LEN) {
        server_.send(400, "text/html; charset=utf-8",
                     buildErrorPage("пароль длиннее 64 символов."));
        return;
    }

    // Пустой пароль при том же непустом хосте - прежний пароль;
    // при новом хосте пустой пароль задает подключение без авторизации
    char savedHost[MQTT_HOST_LEN + 1];
    char savedPass[MQTT_PASS_LEN + 1];
    settings::loadMqttHost(savedHost, sizeof(savedHost));
    settings::loadMqttPass(savedPass, sizeof(savedPass));
    String passValue = pass;
    if (passValue.length() == 0 && host.length() > 0 && host == savedHost) {
        passValue = savedPass;
    }

    // A7: при отказе любой записи - ошибка БЕЗ живого применения:
    // иначе морда подключилась бы к новому брокеру, а после ребута
    // вернулись бы старые настройки. Частичная запись (например, хост
    // записан, порт нет) возможна - принимаем: пользователь видит
    // ошибку и повторяет сохранение целиком
    if (!settings::saveMqttHost(host.c_str()) ||
        !settings::saveMqttPort((uint16_t)portValue) ||
        !settings::saveMqttUser(user.c_str()) ||
        !settings::saveMqttPass(passValue.c_str())) {
        server_.send(500, "text/html; charset=utf-8",
                     buildErrorPage("не удалось записать настройки MQTT в "
                                    "память (NVS). Попробуйте еще раз."));
        return;
    }
    // Живое применение без перезагрузки, как BusyBar: живая сессия
    // закрывается аккуратно, новые настройки применяются из update()
    mqtt().applyBrokerSettings(host.c_str(), (uint16_t)portValue, user.c_str(),
                               passValue.c_str());
    Serial.println("[net] настройки MQTT сохранены и применены");
    server_.sendHeader("Location", "/?saved=mqtt");
    server_.send(303, "text/plain", "");
}

// ----------------------------------------------------------------------------
// Роуты
// ----------------------------------------------------------------------------

void Net::registerHandlers() {
    // Главная страница
    server_.on("/", HTTP_GET, [this]() {
        if (!requestAuthorized(false)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        // A17: отказ heap ДО начала чанка - чистый 500 как до A15:
        // после chunkResponseBegin отправленный заголовок не отозвать.
        // Порог 2 * WEB_PAGE_CHUNK: запас на кусок и рост String
        if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) <
            2 * WEB_PAGE_CHUNK) {
            Serial.printf("[net] мало heap для страницы: maxBlock=%u\n",
                          (unsigned)heap_caps_get_largest_free_block(
                              MALLOC_CAP_8BIT));
            server_.send(500, "text/plain", "page build failed");
            return;
        }
        // A15: страница крупная, целиком в heap не собирается - отдача
        // chunked по мере сборки: заголовок здесь, куски пишет buildPage
        // (контроль обрыва - там же)
        server_.chunkResponseBegin("text/html; charset=utf-8");
        buildPage(server_.arg("saved") == "mqtt");
    });

    // Полное состояние в JSON
    server_.on("/api/state", HTTP_GET, [this]() {
        if (!requestAuthorized(false)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        server_.send(200, "application/json", stateJson());
    });

    // Список сетей в JSON; первый запрос запускает асинхронный скан
    server_.on("/scan", HTTP_GET, [this]() {
        if (!requestAuthorized(false)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        if (scanPhase_ == ScanPhase::Ready && server_.arg("rescan") != "1") {
            server_.send(200, "application/json", scanJson_);
            return;
        }
        // directed-фолбэк wifimgr сейчас владеет радио своим сканом:
        // честное "занято" без запуска второго скана - морда продолжит
        // опрос (JS повторяет запрос) и получит результат позже
        if (wifi::directedScanning()) {
            server_.send(200, "application/json", "{\"status\":\"scanning\"}");
            return;
        }
        if (scanPhase_ != ScanPhase::Running) {
            WiFi.scanDelete();
            // код возврата важен: отказ драйвера (радио занято) не должен
            // защелкивать scanPhase_ в Running на все окно опроса - без
            // защелки следующий запрос тут же повторит старт
            if (WiFi.scanNetworks(true, true, false, WIFI_SCAN_CHAN_MS) ==
                WIFI_SCAN_RUNNING) {
                scanStartMs_ = millis();
                scanPhase_ = ScanPhase::Running;
                // арбитраж радио: directed-фолбэк wifimgr не стартует
                // поверх нашего скана (окно занятости от этой метки)
                wifi::noteWebScan();
            }
        }
        server_.send(200, "application/json", "{\"status\":\"scanning\"}");
    });

    // ---- Действия управления (POST, аргумент val) ----

    // Питание
    server_.on("/api/power", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, 1, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        applyPower(v == 1);
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Яркость
    server_.on("/api/bright", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, 255, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        cfg.bright = (uint8_t)v;
        settings::saveCfg();
        mqtt().markDirty();
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Выбор эффекта (0-21): ответ с параметрами нового эффекта
    server_.on("/api/effect", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, EFFECT_COUNT - 1, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        curEff = (uint8_t)v;
        // выбор эффекта вручную обнуляет отсчет автосмены
        switcher::restartAuto();
        mqtt().markDirty();
        server_.send(200, "application/json", effectJson());
    });

    // Масштаб текущего эффекта
    server_.on("/api/scale", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, 255, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        effs[curEff].scale = (uint8_t)v;
        settings::saveEffs();
        mqtt().markDirty();
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Скорость текущего эффекта
    server_.on("/api/speed", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, 255, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        effs[curEff].speed = (uint8_t)v;
        settings::saveEffs();
        mqtt().markDirty();
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Избранное текущего эффекта. Политика "минимум одна звезда":
    // снятие последней звезды отклоняется сервером (страховка для
    // гонок клиентов и прямых POST); формат ответа прежний, при
    // отказе добавлен reason
    server_.on("/api/fav", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, 1, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        if (!switcher::setFav(v == 1)) {
            server_.send(200, "application/json",
                          "{\"status\":\"err\",\"reason\":\"Нельзя выбрать "
                          "меньше 1 эффекта\"}");
            return;
        }
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Следующий эффект: ручной путь, безусловный шаг (U67), без
    // fav-фильтра; со страницы кнопки нет, роут живет для
    // автоматизаций и симметрии с /api/prev
    server_.on("/api/next", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        switcher::manualNext();
        server_.send(200, "application/json", effectJson());
    });

    // Предыдущий эффект: симметричен /api/next - безусловный шаг
    // назад (U67), без параметров, ответ effectJson
    server_.on("/api/prev", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        switcher::manualPrev();
        server_.send(200, "application/json", effectJson());
    });

    // Автосмена вкл/выкл
    server_.on("/api/autoch", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, 1, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        switcher::setAutoCh(v == 1);
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Случайный порядок автосмены
    server_.on("/api/rndch", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, 1, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        switcher::setRndCh(v == 1);
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Период смены, минут
    server_.on("/api/period", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 1, PERIOD_MAX_MINUTES, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        switcher::setPeriod((uint16_t)v);
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Таймер сна вкл/выкл
    server_.on("/api/turnoff", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 0, 1, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        switcher::setTurnOff(v == 1);
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Таймер сна, минут
    server_.on("/api/offtimer", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        long v;
        if (!parseArgUint("val", 1, PERIOD_MAX_MINUTES, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        switcher::setOffTimer((uint16_t)v);
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Число диодов ленты (пересет ленты, fallback-карта пересчитывается)
    server_.on("/api/ledam", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        // A6: при живой калибровке лентой владеет calib - смену числа
        // диодов не применяем (как /update при калибровке), морда
        // покажет ошибку действия
        if (calib::active()) {
            server_.send(409, "application/json",
                         "{\"status\":\"err\",\"reason\":\"calib\"}");
            return;
        }
        long v;
        if (!parseArgUint("val", 1, LED_MAX, &v)) {
            server_.send(400, "application/json", "{\"status\":\"err\"}");
            return;
        }
        effects::applyLedAm((uint16_t)v);
        settings::saveCfg();
        mqtt().markDirty();
        server_.send(200, "application/json", "{\"status\":\"ok\"}");
    });

    // Сохранение кредов WiFi: из портала - живое подключение без
    // ребута, из работающей сети - отложенная перезагрузка
    server_.on("/save", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        handleSave();
    });

    // Настройки MQTT: сохранение и живое применение без перезагрузки
    server_.on("/mqtt", HTTP_POST, [this]() {
        if (!requestAuthorized(true)) {
            server_.send(403, "text/plain", "Forbidden");
            return;
        }
        handleMqttSave();
    });

    // OTA-аплоад образа (multipart, поле "firmware"). upload-колбэк
    // пишет образ во flash через Update; финальный колбэк отвечает
    // клиенту по результату updateOk_ (Update.end ветки END), а не по
    // isRunning(). Проверки те же, что у остальных POST (CSRF/Host),
    // плюс отказ при активной калибровке: запись во flash во время
    // TLS-сессии калибровки недопустима. Во время записи рендер стоит
    // (otaActive), при успехе лента остается черной до перезагрузки
    server_.on(
        "/update", HTTP_POST,
        [this]() {
            // Отказ Update.begin (нет OTA-раздела или свободной памяти):
            // проверка ПЕРВОЙ, до ветки 403 - иначе begin-отказ
            // (updateAccepted_ уже false) маскировался под auth-отказ
            // с чужой причиной. printError ядра на этих путях печатает
            // "No Error", потому текст явный
            if (updateBeginFail_) {
                Serial.println("[ota] Update.begin отказ: "
                               "нет OTA-раздела или памяти");
                server_.send(500, "application/json",
                             "{\"status\":\"err\",\"reason\":\""
                             "Ошибка записи образа: нет OTA-раздела "
                             "или памяти\"}");
                return;
            }
            // Отказ еще на старте аплоада (CSRF/Host, калибровка или
            // вторая файловая часть после END): тело запроса уже
            // принято и выброшено, объясняем отказ
            if (!updateAccepted_) {
                server_.send(403, "application/json",
                             "{\"status\":\"err\",\"reason\":\"Отказано: "
                             "проверка запроса или режим калибровки\"}");
                return;
            }
            // Ошибка записи (write/end): успех решает только
            // updateOk_ - результат Update.end(true) ветки END;
            // isRunning() после end() всегда false и здесь не
            // проверяется. Лента возвращается к эффектам (снимаем
            // otaActive), страница продолжает опрос состояния.
            // printError до abort: после него код ошибки сброшен
            if (!updateOk_ || Update.hasError()) {
                Update.printError(Serial);
                Update.abort();
                updateAccepted_ = false;
                otaActive = false;
                // откат к обычному режиму: сон - по константе, не true
                // (откат аплоада не должен включать сон вопреки ей)
                WiFi.setSleep(WIFI_MODEM_SLEEP);
                server_.send(500, "application/json",
                             "{\"status\":\"err\",\"reason\":\""
                             "Ошибка записи образа\"}");
                return;
            }
            // Успех: штатная отложенная перезагрузка (как после /save),
            // MQTT по isRestartPending закрывает соединение заранее
            savePendingReboot_ = true;
            rebootAtMs_ = millis() + OTA_REBOOT_DELAY_MS;
            server_.send(200, "application/json", "{\"status\":\"ok\"}");
        },
        [this]() {
            HTTPUpload& upload = server_.upload();
            if (upload.status == UPLOAD_FILE_START) {
                // U86: повторная файловая часть в том же multipart
                // (например, второй файл в поле firmware): END первой
                // части уже закрыл образ (updateOk_ true), вторую
                // запись поверх закрытого образа не начинаем - отказ
                // помнит updateAccepted_ (сброшен ниже), ответ 403
                // финальным колбеком
                bool alreadyEnded = updateOk_;
                // каждая попытка начинается с чистых флагов
                updateAccepted_ = false;
                updateOk_ = false;
                updateBeginFail_ = false;
                if (alreadyEnded) {
                    return;
                }
                if (!requestAuthorized(true) || calib::active()) {
                    // ничего не пишем: отказ помнит updateAccepted_,
                    // ответ - во финальном колбеке
                    return;
                }
                updateAccepted_ = true;
                otaActive = true;
                effects::showBlack();
                // RMT-страховка: кадр гасения успевает полностью уйти
                // до первой записи во flash (однократный короткий delay
                // в обработчике сети, не в loop)
                delay(20);
                // modem sleep душит скорость OTA-передачи: радио
                // держим активным на время аплоада; успешный путь
                // оставляет false до перезагрузки, откат - в ветках
                // отказа и обрыва
                WiFi.setSleep(false);
                Serial.printf("[net] OTA-аплоад: %s\n",
                              upload.filename.c_str());
                if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
                    // образ не принят: устройство остается на прежней
                    // прошивке, лента и опрос состояния живы. Флаг
                    // уводит финальный колбек в ветку 500 с честной
                    // причиной (printError ядра здесь бесполезен:
                    // печатает "No Error", явная строка - там же)
                    Update.abort();
                    updateAccepted_ = false;
                    updateBeginFail_ = true;
                    otaActive = false;
                    WiFi.setSleep(WIFI_MODEM_SLEEP);
                }
            } else if (updateAccepted_ &&
                       upload.status == UPLOAD_FILE_WRITE) {
                if (Update.write(upload.buf, upload.currentSize) !=
                    upload.currentSize) {
                    Update.printError(Serial);
                }
            } else if (updateAccepted_ &&
                       upload.status == UPLOAD_FILE_END) {
                // успех решает только результат end(): после него
                // isRunning() уже false, полагаться на него в финальном
                // колбеке нельзя. Ошибка печатается во финальном
                // колбеке (до abort) - не дублируем здесь
                updateOk_ = Update.end(true);
                if (updateOk_) {
                    Serial.printf("[net] OTA-аплоад принят: %u байт\n",
                                  (unsigned)upload.totalSize);
                    // флаги не снимаем: лента черная до перезагрузки
                }
            } else if (upload.status == UPLOAD_FILE_ABORTED) {
                if (updateOk_) {
                    // END уже прошел, но соединение оборвалось до
                    // финального колбека: образ записан, планируем
                    // перезагрузку здесь, флаги не сбрасываем
                    savePendingReboot_ = true;
                    rebootAtMs_ = millis() + OTA_REBOOT_DELAY_MS;
                } else {
                    // обрыв до конца образа: устройство живо на прежней
                    // прошивке, возвращаемся к рендеру эффектов
                    Update.abort();
                    updateAccepted_ = false;
                    otaActive = false;
                    WiFi.setSleep(WIFI_MODEM_SLEEP);
                }
            }
        });

    // Captive portal: любые неизвестные запросы ведут на главную страницу.
    // Проверки Host здесь нет намеренно: проверочные запросы операционных
    // систем идут с чужими именами, а действия обработчик не выполняет.
    server_.onNotFound([this]() {
        // В портале (включая грейс после успеха) ipText() уже отдает
        // STA-адрес - а клиент висит на точке и поймать его может только
        // адрес точки. Вне портала - прежний ipText()
        const String ip = wifi::inPortal() ? WiFi.softAPIP().toString()
                                           : wifi::ipText();
        if (ip.length() == 0) {
            server_.send(404, "text/plain", "Not found");
            return;
        }
        server_.sendHeader("Location", String("http://") + ip + "/", true);
        server_.send(302, "text/plain", "");
    });
}
