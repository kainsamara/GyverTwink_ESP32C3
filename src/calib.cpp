#include "calib.h"

#include <Arduino.h>
#include <WiFi.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "lwip/sockets.h"

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_system.h"

#include "mbedtls/asn1.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/oid.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include "config.h"
#include "effects.h"
#include "settings.h"
#include "state.h"

// Страница калибровки (единый массив в calib_page.h, склейка литералов
// компилятором)
#include "calib_page.h"

// Владелец флага режима калибровки (extern в state.h)
bool calibActive = false;

// ----------------------------------------------------------------------------
// Сертификат: генерация при первом старте, хранение DER в NVS
// ----------------------------------------------------------------------------

namespace {

// RNG для mbedtls: аппаратный генератор ESP32-C3
int rngCb(void* ctx, unsigned char* out, size_t len) {
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

// Лог отказа mbedtls: код -0xXXXX и текст mbedtls_strerror
// (CONFIG_MBEDTLS_ERROR_STRINGS=y). Все MBEDTLS_ERR_* отрицательные.
void logMbed(const char* what, int code) {
    char text[96];
    mbedtls_strerror(code, text, sizeof(text));
    Serial.printf("[calib] %s: -0x%04X (%s)\n", what,
                  (unsigned)(0 - code), text);
}

// Снимок памяти: свободный heap, крупнейший непрерывный блок 8-бит RAM
// и остаток стека loopTask в СЛОВАХ (uxTaskGetStackHighWaterMark
// возвращает слова по 4 байта; сам стек loopTask - 8192 байт).
void logHeap(const char* where) {
    Serial.printf("[calib] %s: freeHeap=%u, maxBlock=%u, stackHWM=%u words\n",
                  where, (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                  (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

// Имя причины последнего сброса для первой строки старта. Все значения
// esp_reset_reason_t из esp_system.h перечислены явно, default - защита
// от мусорного значения enum
const char* resetReasonName() {
    switch (esp_reset_reason()) {
        case ESP_RST_UNKNOWN: return "UNKNOWN";
        case ESP_RST_POWERON: return "POWERON";
        case ESP_RST_EXT: return "EXT";
        case ESP_RST_SW: return "SW";
        case ESP_RST_PANIC: return "PANIC";
        case ESP_RST_INT_WDT: return "INT_WDT";
        case ESP_RST_TASK_WDT: return "TASK_WDT";
        case ESP_RST_WDT: return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT: return "BROWNOUT";
        case ESP_RST_SDIO: return "SDIO";
        case ESP_RST_USB: return "USB";
        case ESP_RST_JTAG: return "JTAG";
        case ESP_RST_EFUSE: return "EFUSE";
        case ESP_RST_PWR_GLITCH: return "PWR_GLITCH";
        case ESP_RST_CPU_LOCKUP: return "CPU_LOCKUP";
        default: return "OTHER";
    }
}

mbedtls_x509_crt s_cert;      // сертификат сервера (парс из DER)
mbedtls_pk_context s_key;    // приватный ключ (парс из DER)
mbedtls_ssl_config s_conf;    // конфиг сервера (endpoint SERVER)
bool s_confReady = false;
// Откуда взят серт: "NVS" или "generated" (для баннера старта)
const char* s_certSource = "none";

uint8_t s_certDer[CERT_DER_MAX];
size_t s_certDerLen = 0;

// Генерация самоподписанного ECDSA P-256. Валидность: 2024-2054 (30 лет).
// Начало в прошлом: у устройства нет RTC до NTP, серт обязан быть валиден
// сразу после включения. CN и SAN собираются из MDNS_HOSTNAME (A12):
// браузер резолвит страницу калибровки как <MDNS_HOSTNAME>.local, серт
// обязан покрывать ровно это имя. Каждый отказ x509write_crt_set_* и
// mbedtls API логируется и фейлит генерацию целиком: сервер не
// поднимается с явной причиной, а не отдает браузеру битый серт.
bool generateCert() {
    int r;

    // <MDNS_HOSTNAME>.local - CN, SAN DNS1; короткое имя - SAN DNS2.
    // Собираются в рантайме, чтобы смена MDNS_HOSTNAME не могла
    // разъехаться с SAN (литералы врозь - причина A12)
    char fqdn[CERT_FQDN_MAX];
    snprintf(fqdn, sizeof(fqdn), "%s.local", MDNS_HOSTNAME);
    char subject[CERT_SUBJECT_MAX];
    snprintf(subject, sizeof(subject), "CN=%s", fqdn);

    mbedtls_pk_init(&s_key);
    bool ok = false;
    // Рабочий буфер приватного ключа: DER кладется в КОНЕЦ (mbedtls),
    // в NVS уходит хвост со смещением, отдельный блоб не нужен (A16)
    uint8_t keyWork[KEY_DER_MAX + DER_WORK_MARGIN];
    // В keyWork есть секрет: чистим на любом выходе после write_key_der
    bool keyOnStack = false;
    do {
        r = mbedtls_pk_setup(&s_key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
        if (r != 0) {
            logMbed("pk_setup", r);
            break;
        }
        r = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(s_key),
                                rngCb, nullptr);
        if (r != 0) {
            logMbed("ecp_gen_key", r);
            break;
        }

        // Ключ в DER (mbedtls пишет в конец буфера, возвращает длину)
        const int keyLen = mbedtls_pk_write_key_der(&s_key, keyWork, sizeof(keyWork));
        if (keyLen <= 0) {
            logMbed("pk_write_key_der", keyLen);
            break;
        }
        keyOnStack = true;
        const size_t keyLenU = (size_t)keyLen;
        if (keyLenU > KEY_DER_MAX) {
            Serial.println("[calib] ключ не влезает в блоб NVS");
            break;
        }
        const uint8_t* keyDer = keyWork + (sizeof(keyWork) - keyLenU);

        mbedtls_x509write_cert crt;
        mbedtls_x509write_crt_init(&crt);
        bool wrote = false;
        do {
            r = mbedtls_x509write_crt_set_subject_name(&crt, subject);
            if (r != 0) {
                logMbed("set_subject_name", r);
                break;
            }
            r = mbedtls_x509write_crt_set_issuer_name(&crt, subject);
            if (r != 0) {
                logMbed("set_issuer_name", r);
                break;
            }
            mbedtls_x509write_crt_set_subject_key(&crt, &s_key);
            mbedtls_x509write_crt_set_issuer_key(&crt, &s_key);

            // Формат 3.6.7: "YYYYMMDDhhmmss" ровно 14 символов, без Z
            // (см. config.h); возврат не игнорируется
            r = mbedtls_x509write_crt_set_validity(&crt, CERT_NOT_BEFORE,
                                                   CERT_NOT_AFTER);
            if (r != 0) {
                logMbed("set_validity", r);
                break;
            }

            uint8_t serial[16];
            esp_fill_random(serial, sizeof(serial));
            // RFC 5280: serial - положительный INTEGER без ведущего
            // нуля. Старший бит сброшен (знак), следующий установлен
            // (ненулевой первый байт).
            serial[0] &= 0x7F;
            serial[0] |= 0x40;
            r = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial));
            if (r != 0) {
                logMbed("set_serial_raw", r);
                break;
            }
            mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);

            // SAN: DNS <MDNS_HOSTNAME>.local + DNS <MDNS_HOSTNAME> +
            // IP softAP (CERT_SAN_IP). Формат 3.6.7 - список
            // mbedtls_x509_san_list: значение как raw байты в
            // unstructured_name, контекстный тег [n] writer дописывает
            // сам по node.type.
            mbedtls_x509_san_list san[3];
            memset(san, 0, sizeof(san));
            san[0].node.type = MBEDTLS_X509_SAN_DNS_NAME;
            san[0].node.san.unstructured_name.tag = 0;
            san[0].node.san.unstructured_name.len = strlen(fqdn);
            san[0].node.san.unstructured_name.p = (unsigned char*)fqdn;
            san[0].next = &san[1];
            san[1].node.type = MBEDTLS_X509_SAN_DNS_NAME;
            san[1].node.san.unstructured_name.tag = 0;
            san[1].node.san.unstructured_name.len = strlen(MDNS_HOSTNAME);
            san[1].node.san.unstructured_name.p =
                (unsigned char*)MDNS_HOSTNAME;
            san[1].next = &san[2];
            san[2].node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
            san[2].node.san.unstructured_name.tag = 0;
            san[2].node.san.unstructured_name.len = sizeof(CERT_SAN_IP);
            san[2].node.san.unstructured_name.p =
                (unsigned char*)CERT_SAN_IP;
            san[2].next = nullptr;
            r = mbedtls_x509write_crt_set_subject_alternative_name(&crt, san);
            if (r != 0) {
                logMbed("set_subject_alternative_name", r);
                break;
            }

            // basicConstraints CA:FALSE (не-CA серт сервера)
            r = mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1);
            if (r != 0) {
                logMbed("set_basic_constraints", r);
                break;
            }

            // A18: keyUsage digitalSignature + extendedKeyUsage serverAuth -
            // часть браузерных цепочек валидации ожидает их в серте
            r = mbedtls_x509write_crt_set_key_usage(
                &crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE);
            if (r != 0) {
                logMbed("set_key_usage", r);
                break;
            }
            mbedtls_asn1_sequence eku;
            memset(&eku, 0, sizeof(eku));
            eku.buf.tag = MBEDTLS_ASN1_OID;
            eku.buf.len = sizeof(MBEDTLS_OID_SERVER_AUTH) - 1;  // без NUL
            eku.buf.p = (unsigned char*)MBEDTLS_OID_SERVER_AUTH;
            eku.next = nullptr;
            r = mbedtls_x509write_crt_set_ext_key_usage(&crt, &eku);
            if (r != 0) {
                logMbed("set_ext_key_usage", r);
                break;
            }

            // SKI/AKI: самоподписанный серт, issuer key = subject key,
            // поэтому AKI совпадает со SKI
            r = mbedtls_x509write_crt_set_subject_key_identifier(&crt);
            if (r != 0) {
                logMbed("set_subject_key_identifier", r);
                break;
            }
            r = mbedtls_x509write_crt_set_authority_key_identifier(&crt);
            if (r != 0) {
                logMbed("set_authority_key_identifier", r);
                break;
            }

            // Сертификат в DER (тоже в конец буфера)
            uint8_t certWork[CERT_DER_MAX + DER_WORK_MARGIN];
            const int certLen = mbedtls_x509write_crt_der(&crt, certWork,
                                                          sizeof(certWork),
                                                          rngCb, nullptr);
            if (certLen <= 0 || (size_t)certLen > sizeof(s_certDer)) {
                if (certLen < 0) {
                    logMbed("x509write_crt_der", certLen);
                } else {
                    Serial.printf("[calib] x509write_crt_der: серт %d байт "
                                  "не влезает в буфер NVS\n", certLen);
                }
                break;
            }
            memcpy(s_certDer, certWork + sizeof(certWork) - certLen,
                   (size_t)certLen);
            s_certDerLen = (size_t)certLen;
            wrote = true;
        } while (false);
        mbedtls_x509write_crt_free(&crt);
        if (!wrote) {
            break;
        }

        // A10: порядок записи NVS - сброс метки версии -> блобы -> метка.
        // Обрыв питания посередине не оставит метку v3 со старыми блобами:
        // без метки loadOrGenerate перегенерирует. Отказ сброса не
        // останавливает запись: метка ниже перезаписывается после блобов,
        // а старая метка ниже CERT_BLOB_VER после смены версии серта
        if (!settings::resetCertVer()) {
            Serial.println("[calib] сброс метки версии серта не удался, "
                           "продолжаем");
        }
        // Метка версии пишется ТОЛЬКО после успеха обеих записей
        if (!settings::saveCert(s_certDer, s_certDerLen)) {
            break;  // причина в логе settings
        }
        if (!settings::saveKey(keyDer, keyLenU)) {
            break;
        }
        if (!settings::saveCertVer()) {
            break;
        }
        Serial.println("[calib] сертификат сгенерирован и сохранен в NVS");
        s_certSource = "generated";
        ok = true;
    } while (false);

    // A16: приватный ключ не остается на стеке - чистим на любом выходе
    // после записи DER в keyWork (успех и любая ошибка)
    if (keyOnStack) {
        memset(keyWork, 0, sizeof(keyWork));
    }

    // s_key инициализирован ЛОКАЛЬНО для генерации: освобождаем на всех
    // путях (успех и любая ошибка после pk_init) - сервер поднимает
    // собственный контекст из NVS в loadOrGenerate
    if (!ok) {
        mbedtls_pk_free(&s_key);
    }
    return ok;
}

// Загрузка сертификата и ключа: из NVS, при отсутствии, версии блоба не
// той или несовпадении пары серт/ключ - генерация. Серт версии блоба не
// той (ключ "tlsver") приравнивается к отсутствию: старые серты
// перегенерируются по новым правилам.
bool loadOrGenerate() {
    mbedtls_x509_crt_init(&s_cert);
    mbedtls_pk_init(&s_key);

    size_t keyLen = 0;
    static uint8_t keyDer[KEY_DER_MAX];
    const uint8_t storedVer = settings::certVersion();
    if (storedVer == CERT_BLOB_VER) {
        if (settings::loadCert(s_certDer, sizeof(s_certDer), &s_certDerLen) &&
            settings::loadKey(keyDer, sizeof(keyDer), &keyLen)) {
            int bad = 0;
            const int rc = mbedtls_x509_crt_parse_der(&s_cert, s_certDer,
                                                      s_certDerLen);
            if (rc != 0) {
                logMbed("crt_parse_der", rc);
                bad = 1;
            } else {
                const int rk = mbedtls_pk_parse_key(&s_key, keyDer, keyLen,
                                                    nullptr, 0, rngCb,
                                                    nullptr);
                if (rk != 0) {
                    logMbed("pk_parse_key", rk);
                    bad = 1;
                } else {
                    // A10: пара из NVS обязана совпадать. Серт и ключ
                    // пишутся отдельными блобами: частичная перезапись
                    // или мусор ловятся здесь, а не первым отказом
                    // хендшейка у браузера
                    const int rp = mbedtls_pk_check_pair(&s_cert.pk, &s_key,
                                                         rngCb, nullptr);
                    if (rp != 0) {
                        logMbed("pk_check_pair", rp);
                        Serial.println("[calib] серт и ключ из NVS не "
                                       "совпадают, перегенерация");
                        bad = 1;
                    }
                }
            }
            if (!bad) {
                Serial.println("[calib] сертификат загружен из NVS");
                s_certSource = "NVS";
                memset(keyDer, 0, sizeof(keyDer));
                return true;
            }
        } else {
            Serial.println("[calib] блобы серта/ключа не читаются, "
                           "перегенерация");
        }
    } else {
        // Смена CERT_BLOB_VER (например v2 -> v3): серты со старым SAN
        // или без keyUsage перегенерируются автоматически
        Serial.printf("[calib] версия блоба серта %u (нужна %u): "
                      "перегенерация\n",
                      (unsigned)storedVer, (unsigned)CERT_BLOB_VER);
    }
    // Нет записи, версия не та, мусор или несовпадение пары: генерируем
    // заново (перезапишет NVS)
    mbedtls_x509_crt_free(&s_cert);
    mbedtls_pk_free(&s_key);
    if (!generateCert()) {
        return false;
    }
    // Пик стека и heap генерации: генерация идет в кадре loopTask
    logHeap("certgen");
    // После generateCert ВСЕГДА: контекст ключа остался в s_key -
    // освобождаем и поднимаем заново, ключ перечитываем из NVS (его
    // только что записал generateCert). Сервер живет только на чистых
    // контекстах, разобранных из хранилища
    mbedtls_x509_crt_init(&s_cert);
    mbedtls_pk_free(&s_key);
    mbedtls_pk_init(&s_key);
    keyLen = 0;
    if (!settings::loadKey(keyDer, sizeof(keyDer), &keyLen)) {
        Serial.println("[calib] ключ не читается из NVS после генерации");
        return false;
    }
    const int rc = mbedtls_x509_crt_parse_der(&s_cert, s_certDer, s_certDerLen);
    if (rc != 0) {
        logMbed("crt_parse_der (новый серт)", rc);
        return false;
    }
    const int rk = mbedtls_pk_parse_key(&s_key, keyDer, keyLen, nullptr, 0,
                                        rngCb, nullptr);
    if (rk != 0) {
        logMbed("pk_parse_key (новый ключ)", rk);
        return false;
    }
    // Самопроверка только что записанных блобов (A10)
    const int rp = mbedtls_pk_check_pair(&s_cert.pk, &s_key, rngCb, nullptr);
    if (rp != 0) {
        logMbed("pk_check_pair (новая пара)", rp);
        return false;
    }
    memset(keyDer, 0, sizeof(keyDer));
    return true;
}

// ----------------------------------------------------------------------------
// TLS-сессия: один клиент, неблокирующие BIO на lwip сокет
// ----------------------------------------------------------------------------

int s_listenFd = -1;
int s_clientFd = -1;

enum class Sess : uint8_t { Idle, Handshake, Read, Write };
Sess s_state = Sess::Idle;
mbedtls_ssl_context s_ssl;
uint32_t s_stateMs = 0;
// Метка последнего запроса в режиме калибровки: без запросов дольше
// CALIB_IDLE_TIMEOUT_MS режим выключается штатно (закрытая или
// зависшая вкладка не держит эффекты на паузе до ребута)
uint32_t s_modeMs = 0;

// HTTP накопление: заголовки и тело в фиксированных буферах (без
// конкатенаций на каждый байт). Размер +1 под терминатор при разборе.
// A15: буферы выделяются в heap при открытии сессии и освобождаются в
// closeSession - в покое не держат ~10 КБ статической памяти
uint8_t* s_head = nullptr;  // CALIB_HEAD_MAX + 1
uint16_t s_headLen = 0;
bool s_headDone = false;
uint16_t s_bodyNeed = 0;   // Content-Length
uint16_t s_bodyLen = 0;    // прочитано тела
static_assert(CALIB_BODY_MAX <= UINT16_MAX, "CALIB_BODY_MAX в uint16_t");

uint8_t* s_body = nullptr;  // CALIB_BODY_MAX + 1

// Порция чтения из TLS за один проход loop: файловый буфер, не стек
// loopTask (хендшейк и разбор идут в его кадре, стек 8192 байт дорог)
uint8_t s_readBuf[CALIB_READ_CHUNK];

// Ответ (headers + body одним куском), отправка по частям
String s_resp;
uint32_t s_respPos = 0;
// Ответ завершается закрытием сессии (413/переполнение заголовков)
bool s_closeAfter = false;

// bioSend/bioRecv: контекст - указатель на s_clientFd
int bioSend(void* ctx, const unsigned char* buf, size_t len) {
    const int fd = *(const int*)ctx;
    const int n = send(fd, buf, len, MSG_DONTWAIT);
    if (n >= 0) {
        return n;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

int bioRecv(void* ctx, unsigned char* buf, size_t len) {
    const int fd = *(const int*)ctx;
    const int n = recv(fd, buf, len, MSG_DONTWAIT);
    if (n > 0) {
        return n;
    }
    if (n == 0) {
        // удаленная сторона закрыла соединение
        return MBEDTLS_ERR_SSL_CONN_EOF;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

// Штатный выход из режима калибровки: флаг вниз, лента гасится (при
// включенном питании эффекты перекрасят ее на ближайшем кадре, при
// выключенном - останется черной). Повторный вызов ничего не делает
void exitCalibMode() {
    if (!calibActive) {
        return;
    }
    calibActive = false;
    effects::fillShow(CRGB::Black, 0);
    Serial.println("[calib] режим калибровки выключен");
}

void closeSession(const char* reason) {
    if (s_clientFd >= 0) {
        mbedtls_ssl_close_notify(&s_ssl);
        close(s_clientFd);
        s_clientFd = -1;
    }
    mbedtls_ssl_free(&s_ssl);
    s_resp = String();
    // A15: буферы HTTP-разбора жили только на время сессии
    free(s_head);
    s_head = nullptr;
    free(s_body);
    s_body = nullptr;
    // флаг 413/переполнения заголовков не должен протекать в новую сессию
    s_closeAfter = false;
    // соединение закрыто: если режим калибровки еще шел (клиент ушел
    // без POST cancel) - штатный выход
    exitCalibMode();
    if (reason != nullptr) {
        Serial.printf("[calib] сессия закрыта: %s\n", reason);
    }
    s_state = Sess::Idle;
}

// ----------------------------------------------------------------------------
// Разбор HTTP
// ----------------------------------------------------------------------------

// Извлечение нормализованного хоста из URL Origin/Referer (как
// hostFromUrl в net.cpp): "http://host:port/path" -> "host", в нижнем
// регистре. Принимает уже чистое значение заголовка - без \r\n и
// краевого мусора (A1: старый вариант брал const char* внутрь s_head и
// дотягивал хвост следующих заголовков, из-за чего хост Origin/Referer
// никогда не совпадал с Host и POST получал 403)
String hostFromUrl(const String& url) {
    const int schemeEnd = url.indexOf("://");
    if (schemeEnd < 0) {
        return String();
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

// Поиск значения заголовка в накопленных заголовках (регистронезависимо).
// Возвращает указатель внутри s_head на начало значения или nullptr.
const char* findHeader(const char* name) {
    const size_t nameLen = strlen(name);
    const uint16_t len = s_headLen;
    uint16_t i = 0;
    while (i < len) {
        // конец строки заголовка
        uint16_t eol = i;
        while (eol + 1 < len && !(s_head[eol] == '\r' && s_head[eol + 1] == '\n')) {
            ++eol;
        }
        if (eol + 1 >= len) {
            return nullptr;
        }
        if ((size_t)(eol - i) > nameLen) {
            uint16_t j = i;
            bool match = true;
            for (size_t k = 0; k < nameLen; ++k) {
                char a = s_head[j + k];
                char b = name[k];
                if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
                if (a != b) {
                    match = false;
                    break;
                }
            }
            if (match && s_head[i + nameLen] == ':') {
                // A5: после двоеточия пропускаем любые OWS (пробелы и
                // табы, RFC 9110), а не требуем ровно один пробел
                uint16_t val = i + nameLen + 1;
                while (val < len &&
                       (s_head[val] == ' ' || s_head[val] == '\t')) {
                    ++val;
                }
                return (const char*)&s_head[val];
            }
        }
        i = eol + 2;
    }
    return nullptr;
}

// Значение заголовка как чистая строка: копия от findHeader до конца
// строки ("\r\n" через strstr), trim() по краям. Заголовок отсутствует -
// пустая String (A1: единственная точка, где значение заголовка
// обрезается до своей строки, без хвоста следующих заголовков)
String headerValue(const char* name) {
    const char* v = findHeader(name);
    if (v == nullptr) {
        return String();
    }
    const char* eol = strstr(v, "\r\n");
    String value(v, eol != nullptr ? (size_t)(eol - v) : strlen(v));
    value.trim();
    return value;
}

// Значение заголовка для лога (A3): байты вне 0x20-0x7E заменяются на
// '.', обрезка 80 символов
String logSafe(const String& in) {
    String out;
    const size_t n = in.length() < 80 ? in.length() : 80;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const char c = in.charAt(i);
        out += (c >= 0x20 && c <= 0x7E) ? c : '.';
    }
    return out;
}

// Нормализованный Host (без порта, нижний регистр), через headerValue
String requestHost() {
    String host = headerValue("Host");
    const int colon = host.indexOf(':');
    if (colon >= 0) {
        host = host.substring(0, colon);
    }
    host.toLowerCase();
    return host;
}

// Host-whitelist (как requestHostOk в net.cpp, A4): хост должен быть IP
// одного из интерфейсов или именем mDNS; чужой Host отсекает DNS
// rebinding
bool requestHostOk() {
    const String host = requestHost();
    return host == WiFi.localIP().toString() ||
           host == WiFi.softAPIP().toString() ||
           host == String(MDNS_HOSTNAME) ||
           host == String(MDNS_HOSTNAME) + ".local";
}

// Лог отказа POST с фактическими значениями (A3): причина и Host/
// Origin/Referer после logSafe
void logPostDenied(const char* why, const String& origin,
                   const String& referer) {
    Serial.printf("[calib] POST отклонен (%s): host=%s origin=%s "
                  "referer=%s\n",
                  why, logSafe(requestHost()).c_str(),
                  logSafe(origin).c_str(), logSafe(referer).c_str());
}

// Проверка POST как requestAuthorized(true) в net.cpp: Host обязан
// пройти whitelist (requestHostOk - первым шагом, A4), а хост
// Origin/Referer при наличии - совпадать с Host, иначе запрос пришел
// со сторонней страницы (CSRF). Оба отсутствуют - POST допускается
bool postAuthorized() {
    const String origin = headerValue("Origin");
    const String referer = headerValue("Referer");
    if (!requestHostOk()) {
        logPostDenied("host", origin, referer);
        return false;
    }
    const String host = requestHost();
    if (origin.length() > 0 && hostFromUrl(origin) != host) {
        logPostDenied("origin", origin, referer);
        return false;
    }
    if (referer.length() > 0 && hostFromUrl(referer) != host) {
        logPostDenied("referer", origin, referer);
        return false;
    }
    return true;
}

// Сборка ответа: статус, тип, тело. Connection: keep-alive.
// Единая точка лога всех ответов (A3), включая 413 и headers-too-large
void buildResponse(const char* status, const char* type, const String& body) {
    s_resp = String();
    s_resp.reserve(96 + body.length());
    s_resp += "HTTP/1.1 ";
    s_resp += status;
    s_resp += "\r\nContent-Type: ";
    s_resp += type;
    s_resp += "\r\nContent-Length: ";
    s_resp += body.length();
    s_resp += "\r\nConnection: keep-alive\r\n\r\n";
    s_resp += body;
    Serial.printf("[calib] <- %s (%u B)\n", status,
                  (unsigned)body.length());
    s_respPos = 0;
    s_state = Sess::Write;
}

// Разбор числа из тела JSON по ключу: {"n":123}.
// keyWithColon - ключ вместе с двоеточием, например "\"n\":"
bool jsonFindNumber(const char* body, const char* keyWithColon, long* out) {
    const char* p = strstr(body, keyWithColon);
    if (p == nullptr) {
        return false;
    }
    p += strlen(keyWithColon);
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    if (*p < '0' || *p > '9') {
        return false;
    }
    *out = strtol(p, nullptr, 10);
    return true;
}

// Проход по массиву coords: [[x,y],[x,y],...]. write=false - только
// валидация и подсчет ВСЕХ пар, true - запись в xy (не более maxPairs).
// Возвращает полное число пар, 0xFFFF при ошибке формата или диапазона.
uint16_t coordsWalk(char* body, uint16_t maxPairs, bool write) {
    char* p = strstr(body, "\"coords\"");
    if (p == nullptr) {
        return 0xFFFF;
    }
    p = strchr(p + 8, '[');
    if (p == nullptr) {
        return 0xFFFF;
    }
    ++p;  // внутри массива
    uint16_t count = 0;
    while (true) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == ',') {
            ++p;
        }
        if (*p == ']') {
            break;
        }
        if (*p != '[') {
            return 0xFFFF;
        }
        ++p;
        char* end = nullptr;
        const long x = strtol(p, &end, 10);
        if (end == p) {
            return 0xFFFF;
        }
        p = end;
        while (*p == ' ' || *p == ',') {
            ++p;
        }
        const long y = strtol(p, &end, 10);
        if (end == p) {
            return 0xFFFF;
        }
        p = end;
        while (*p == ' ') {
            ++p;
        }
        if (*p != ']') {
            return 0xFFFF;
        }
        ++p;
        if (x < 0 || x > 255 || y < 0 || y > 255) {
            return 0xFFFF;
        }
        if (write && count < maxPairs) {
            xy[count][0] = (uint8_t)x;
            xy[count][1] = (uint8_t)y;
        }
        ++count;
    }
    return count;
}

// Разбор массива coords длиной ровно maxPairs двумя проходами через
// coordsWalk. Первый проход ничего не пишет: массив обязан быть
// полным и валидным до конца, иначе 400 без единой записи в xy -
// кривое или неполное тело не портит действующую карту
uint16_t jsonParseCoords(char* body, uint16_t maxPairs) {
    const uint16_t total = coordsWalk(body, maxPairs, false);
    if (total != maxPairs) {
        // 0xFFFF - ошибка формата, меньше maxPairs - неполный массив
        return total;
    }
    coordsWalk(body, maxPairs, true);
    return maxPairs;
}

// Пересчет mm по математике parsing.ino (команда 3,2 оригинала)
void recomputeMm() {
    mm.minY = 255;
    mm.maxY = 0;
    mm.minX = 255;
    mm.maxX = 0;
    for (uint16_t i = 0; i < cfg.ledAm && i < LED_MAX; i++) {
        if (xy[i][0] < mm.minX) mm.minX = xy[i][0];
        if (xy[i][0] > mm.maxX) mm.maxX = xy[i][0];
        if (xy[i][1] < mm.minY) mm.minY = xy[i][1];
        if (xy[i][1] > mm.maxY) mm.maxY = xy[i][1];
    }
    mm.w = mm.maxX - mm.minX;
    mm.h = mm.maxY - mm.minY;
}

// ----------------------------------------------------------------------------
// Роуты
// ----------------------------------------------------------------------------

void routeGet(const char* path) {
    // GET-защита как requestAuthorized(false) в net.cpp: Host обязан
    // пройти whitelist (A4); Origin для GET не проверяем - прямые
    // заходы по IP без Origin допускаются
    if (!requestHostOk()) {
        buildResponse("403 Forbidden", "text/plain", "Forbidden");
        return;
    }
    if (strcmp(path, "/api/state") == 0) {
        char body[96];
        snprintf(body, sizeof(body),
                 "{\"ledAm\":%u,\"calib\":%s,\"active\":%s}",
                 (unsigned)cfg.ledAm, calibValid ? "true" : "false",
                 calibActive ? "true" : "false");
        buildResponse("200 OK", "application/json", body);
        return;
    }
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        // A15: страница собирается прямо в буфер ответа - без
        // промежуточной String-копии body (минус ~20 КБ heap в момент
        // отдачи, литеральный резерв не нужен). CALIB_PAGE - массив во
        // flash, длина известна на компиляции: Content-Length точный,
        // reserve - под фактический размер
        const size_t pageLen = sizeof(CALIB_PAGE) - 1;
        char head[CALIB_PAGE_HEAD_MAX];
        const int hn = snprintf(
            head, sizeof(head),
            "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Content-Length: %u\r\nConnection: keep-alive\r\n\r\n",
            (unsigned)pageLen);
        if (hn < 0 || (size_t)hn >= sizeof(head)) {
            buildResponse("500 Internal Server Error", "text/plain",
                          "head overflow");
            return;
        }
        s_resp = String();
        s_resp.reserve((size_t)hn + pageLen);
        s_resp += head;
        s_resp += CALIB_PAGE;
        // Страховка от обрезанной страницы (heap кончился при сборке):
        // битый html не отдаем клиенту
        if (!s_resp.endsWith("</html>")) {
            Serial.printf("[calib] страница обрезана: len=%u, maxBlock=%u\n",
                          (unsigned)s_resp.length(),
                          heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            buildResponse("500 Internal Server Error", "text/plain",
                          "page build failed");
            return;
        }
        Serial.printf("[calib] <- 200 OK (%u B)\n", (unsigned)pageLen);
        s_respPos = 0;
        s_state = Sess::Write;
        return;
    }
    buildResponse("404 Not Found", "text/plain", "not found");
}

void routePost(const char* path) {
    // POST-защита: Origin/Referer как в net.cpp
    if (!postAuthorized()) {
        buildResponse("403 Forbidden", "application/json",
                      "{\"status\":\"forbidden\"}");
        return;
    }
    // тело обязано быть завершенным нулем для strstr
    s_body[s_bodyLen] = '\0';

    if (strcmp(path, "/api/calib/start") == 0) {
        calibActive = true;
        s_modeMs = millis();
        effects::fillShow(CRGB::Black, 0);
        Serial.println("[calib] режим калибровки включен");
        buildResponse("200 OK", "application/json", "{\"status\":\"ok\"}");
        return;
    }
    if (strcmp(path, "/api/calib/cancel") == 0) {
        exitCalibMode();
        buildResponse("200 OK", "application/json", "{\"status\":\"ok\"}");
        return;
    }
    if (strcmp(path, "/api/calib/led") == 0) {
        long n = -1;
        const bool hasN = jsonFindNumber((const char*)s_body, "\"n\":", &n);
        if (!calibActive) {
            // A3: номера в теле может не быть - тогда n=-1
            Serial.printf("[calib] led: n=%ld active=0\n", hasN ? n : -1);
            buildResponse("400 Bad Request", "application/json",
                          "{\"status\":\"err\",\"reason\":\"not active\"}");
            return;
        }
        if (!hasN || n < 0 || (uint32_t)n >= cfg.ledAm) {
            buildResponse("400 Bad Request", "application/json",
                          "{\"status\":\"err\"}");
            return;
        }
        // как parsing.ino (3,1): очистить ленту, зажечь диод белым, show 200
        effects::fillShow(CRGB::Black, 0);
        leds[n] = CRGB::White;
        effects::showLeds(CALIB_LED_BRIGHT);
        buildResponse("200 OK", "application/json", "{\"status\":\"ok\"}");
        return;
    }
    if (strcmp(path, "/api/calib/finish") == 0) {
        if (!calibActive) {
            buildResponse("400 Bad Request", "application/json",
                          "{\"status\":\"err\",\"reason\":\"not active\"}");
            return;
        }
        const uint16_t pairs = jsonParseCoords((char*)s_body, cfg.ledAm);
        if (pairs != cfg.ledAm) {
            // карта обязана быть полной: неполная запись исказила бы ленту
            buildResponse("400 Bad Request", "application/json",
                          "{\"status\":\"err\",\"reason\":\"bad coords\"}");
            return;
        }
        // пересчет mm как parsing.ino (3,2) и запись в NVS одним блобом
        // "cmap" (A5): запись атомарна, обрыв питания не оставит новую
        // карту со старыми габаритами
        recomputeMm();
        // A16: xy в RAM уже новая независимо от успеха записи NVS -
        // calibCount обязан соответствовать RAM-карте. При неудачной
        // записи NVS сохранит старую карту, и calibCount пересчитается
        // с нее на следующем старте
        calibCount = cfg.ledAm;
        if (!settings::saveMap()) {
            // карта в RAM пересчитана и валидна, но после перезагрузки
            // ее не будет: честная ошибка без выхода из режима,
            // finish можно повторить
            buildResponse("500 Internal Server Error", "application/json",
                          "{\"status\":\"err\",\"reason\":\"nvs write "
                          "failed\"}");
            return;
        }
        calibValid = true;
        exitCalibMode();
        char body[96];
        snprintf(body, sizeof(body),
                 "{\"status\":\"ok\",\"mm\":{\"w\":%u,\"h\":%u}}",
                 (unsigned)mm.w, (unsigned)mm.h);
        Serial.printf("[calib] карта записана (%u диодов)\n", pairs);
        buildResponse("200 OK", "application/json", body);
        return;
    }
    buildResponse("404 Not Found", "text/plain", "not found");
}

void dispatchRequest() {
    // завершаем первую строку нулем: s_head оканчивается \r\n\r\n
    s_head[s_headLen] = '\0';
    char method[8] = {0};
    char path[32] = {0};
    if (sscanf((const char*)s_head, "%7s %31s", method, path) != 2) {
        buildResponse("400 Bad Request", "text/plain", "bad request");
        return;
    }
    // отсечь query-часть пути
    char* q = strchr(path, '?');
    if (q != nullptr) {
        *q = '\0';
    }

    if (strcmp(method, "GET") == 0) {
        // A3: вход запроса в логе - метод и путь
        Serial.printf("[calib] -> GET %s\n", path);
        routeGet(path);
    } else if (strcmp(method, "POST") == 0) {
        Serial.printf("[calib] -> POST %s body=%u\n", path,
                      (unsigned)s_bodyNeed);
        routePost(path);
    } else {
        buildResponse("400 Bad Request", "text/plain", "bad request");
    }
}

// ----------------------------------------------------------------------------
// Помощники чтения запроса
// ----------------------------------------------------------------------------

void startBody() {
    // заголовки закончились: разбираем Content-Length
    const char* cl = findHeader("Content-Length");
    s_bodyNeed = 0;
    if (cl != nullptr) {
        const long v = strtol(cl, nullptr, 10);
        if (v > 0 && v <= CALIB_BODY_MAX) {
            s_bodyNeed = (uint16_t)v;
        } else if (v > CALIB_BODY_MAX) {
            // тело больше буфера: сразу отвечаем 413 и рвем соединение,
            // не молчим до таймаута
            s_closeAfter = true;
            buildResponse("413 Payload Too Large", "text/plain",
                          "payload too large");
            return;
        }
    }
    s_bodyLen = 0;
}

void onBytes(const uint8_t* data, uint16_t len) {
    // каждый пришедший запрос продлевает окно режима калибровки
    s_modeMs = millis();
    uint16_t pos = 0;
    while (pos < len) {
        if (!s_headDone) {
            // накапливаем заголовки до \r\n\r\n
            while (pos < len && !s_headDone) {
                s_head[s_headLen++] = data[pos++];
                if (s_headLen >= 4 &&
                    s_head[s_headLen - 4] == '\r' && s_head[s_headLen - 3] == '\n' &&
                    s_head[s_headLen - 2] == '\r' && s_head[s_headLen - 1] == '\n') {
                    s_headDone = true;
                    startBody();
                    if (s_closeAfter) {
                        return;  // 413 уже построен, тело не читаем
                    }
                }
                // Блок заголовков ровно CALIB_HEAD_MAX с \r\n\r\n в конце
                // валиден: s_headDone уже поставлен, 400 не отвечаем
                if (!s_headDone && s_headLen >= CALIB_HEAD_MAX) {
                    // заголовки не влезли: отвечаем 400 и рвем соединение
                    s_closeAfter = true;
                    Serial.printf("[calib] заголовки не влезли: %u байт\n",
                                  (unsigned)s_headLen);
                    buildResponse("400 Bad Request", "text/plain",
                                  "headers too large");
                    return;
                }
            }
        } else {
            // накапливаем тело
            const uint16_t room =
                (uint16_t)(s_bodyNeed > s_bodyLen ? s_bodyNeed - s_bodyLen : 0);
            const uint16_t take = (len - pos < room) ? (uint16_t)(len - pos) : room;
            if (take > 0) {
                memcpy(s_body + s_bodyLen, data + pos, take);
                s_bodyLen += take;
            }
            pos += take;
            if (take == 0) {
                // лишние байты сверх Content-Length: не бывает валидного
                // запроса, следующий проход распознает новый запрос
                pos = len;
            }
        }
    }
    // запрос полный: разбор
    if (s_headDone && s_bodyLen >= s_bodyNeed) {
        dispatchRequest();
    }
}

void resetForNextRequest() {
    s_headLen = 0;
    s_headDone = false;
    s_bodyLen = 0;
    s_bodyNeed = 0;
    s_closeAfter = false;
    s_state = Sess::Read;
}

}  // namespace

// ----------------------------------------------------------------------------
// Публичный API
// ----------------------------------------------------------------------------

bool calib::active() {
    return calibActive;
}

void calib::begin() {
    // A15: причина сброса первой строкой ДО генерации серта - boot-loop
    // внутри loadOrGenerate тоже покажет ее в логе
    Serial.printf("[calib] причина сброса: %s\n", resetReasonName());
    if (!loadOrGenerate()) {
        Serial.println("[calib] не удалось подготовить сертификат, "
                       "сервер калибровки не запущен");
        return;
    }

    mbedtls_ssl_config_init(&s_conf);
    const int rd = mbedtls_ssl_config_defaults(&s_conf, MBEDTLS_SSL_IS_SERVER,
                                               MBEDTLS_SSL_TRANSPORT_STREAM,
                                               MBEDTLS_SSL_PRESET_DEFAULT);
    if (rd != 0) {
        logMbed("ssl_config_defaults", rd);
        return;
    }
    mbedtls_ssl_conf_rng(&s_conf, rngCb, nullptr);
    // клиентский сертификат не требуется: калибрует владелец гирлянды
    mbedtls_ssl_conf_authmode(&s_conf, MBEDTLS_SSL_VERIFY_NONE);
    const int ro = mbedtls_ssl_conf_own_cert(&s_conf, &s_cert, &s_key);
    if (ro != 0) {
        logMbed("ssl_conf_own_cert", ro);
        return;
    }

    // A1/A7: socket/bind/listen - отдельные проверки, errno+strerror
    // в логе говорит, что именно не вышло (A17)
    s_listenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (s_listenFd < 0) {
        Serial.printf("[calib] socket failed: errno=%d (%s)\n", errno,
                      strerror(errno));
        return;
    }
    int one = 1;
    setsockopt(s_listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(CALIB_PORT);
    if (bind(s_listenFd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        Serial.printf("[calib] bind failed: errno=%d (%s)\n", errno,
                      strerror(errno));
        close(s_listenFd);
        s_listenFd = -1;
        return;
    }
    // A7: backlog CALIB_BACKLOG - браузер открывает параллельные
    // соединения (keep-alive + новые), очередь SYN их переживает;
    // лишние закрывает ветка отклонения в update
    if (listen(s_listenFd, CALIB_BACKLOG) != 0) {
        Serial.printf("[calib] listen failed: errno=%d (%s)\n", errno,
                      strerror(errno));
        close(s_listenFd);
        s_listenFd = -1;
        return;
    }
    // A14: неблокирующий режим слушающего сокета обязателен - без него
    // accept в update блокировал бы loopTask
    if (fcntl(s_listenFd, F_SETFL, O_NONBLOCK) < 0) {
        Serial.printf("[calib] fcntl(listen, O_NONBLOCK) failed: errno=%d "
                      "(%s)\n", errno, strerror(errno));
        close(s_listenFd);
        s_listenFd = -1;
        return;
    }
    // A5: сервер поднят только после успешного listen - флаг
    // готовности ставится здесь, а не после own_cert; update гейтится
    // по нему и по s_listenFd, accept по закрытому дескриптору
    // невозможен
    s_confReady = true;
    Serial.printf("[calib] HTTPS-сервер калибровки: порт %u, сертификат: %s\n",
                  (unsigned)CALIB_PORT, s_certSource);
}

void calib::update() {
    // A5: обслуживание только при живом слушающем сокете (флаг
    // готовности ставится после успешного listen)
    if (!s_confReady || s_listenFd < 0) {
        return;
    }

    // Режим калибровки без запросов дольше CALIB_IDLE_TIMEOUT_MS -
    // штатный выход: закрытая или зависшая вкладка не держит эффекты
    // на паузе до ребута
    if (calibActive && (millis() - s_modeMs) > CALIB_IDLE_TIMEOUT_MS) {
        Serial.println("[calib] таймаут простоя режима калибровки");
        exitCalibMode();
    }

    // A7/A13: при живой сессии новые соединения принимаются и сразу
    // закрываются - backlog не копит браузерные сокеты, они не висят
    // мертвым грузом до таймаута lwIP. Осознанное ограничение: одна
    // TLS-сессия (хендшейк держит ~33 КБ heap), страница калибровки
    // шлет запросы последовательно, параллельного клиента не бывает
    if (s_state != Sess::Idle) {
        struct sockaddr_in cli;
        socklen_t cliLen = sizeof(cli);
        const int extra = accept(s_listenFd, (struct sockaddr*)&cli, &cliLen);
        if (extra >= 0) {
            close(extra);
            // A3: адрес пира в логе. inet_ntoa и ntohs доступны через
            // уже включенный lwip/sockets.h (lwip/inet.h + lwip/def.h);
            // отдельный include <arpa/inet.h> не нужен (в пакете он
            // лишь форвардит в lwip/inet.h)
            Serial.printf("[calib] второй клиент отклонен (%s:%u)\n",
                          inet_ntoa(cli.sin_addr),
                          (unsigned)ntohs(cli.sin_port));
        }
    }

    switch (s_state) {
        case Sess::Idle: {
            // неблокирующий accept: одна TLS-сессия одновременно, лишние
            // соединения закрыты веткой отклонения выше (A7)
            struct sockaddr_in cli;
            socklen_t cliLen = sizeof(cli);
            const int fd = accept(s_listenFd, (struct sockaddr*)&cli, &cliLen);
            if (fd < 0) {
                // Q3: EAGAIN - штатный пустой poll, без лога; прочие
                // ошибки errno - в лог
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    Serial.printf("[calib] accept failed: errno=%d (%s)\n",
                                  errno, strerror(errno));
                }
                return;
            }
            // A14: без неблокирующего режима клиента FSM зависнет в
            // recv - соединение закрываем и ждем следующего
            if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
                Serial.printf("[calib] fcntl(client, O_NONBLOCK) failed: "
                              "errno=%d (%s)\n", errno, strerror(errno));
                close(fd);
                return;
            }
            // A9: Нагл выключен - мелкие HTTP-ответы калибровки уходят
            // сразу, не ждут склейки с ACK; отказ не рвет сессию
            const int nd = 1;
            if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd)) != 0) {
                Serial.printf("[calib] TCP_NODELAY не установлен: errno=%d (%s)\n",
                              errno, strerror(errno));
            }
            logHeap("accept");
            mbedtls_ssl_init(&s_ssl);
            const int rs = mbedtls_ssl_setup(&s_ssl, &s_conf);
            if (rs != 0) {
                logMbed("ssl_setup", rs);
                close(fd);
                mbedtls_ssl_free(&s_ssl);
                return;
            }
            s_clientFd = fd;
            mbedtls_ssl_set_bio(&s_ssl, &s_clientFd, bioSend, bioRecv, nullptr);
            // A15: буферы HTTP-разбора - heap на время сессии. Отказ
            // выделения не роняет прошивку: сокет закрываем вручную, НЕ
            // через closeSession (там close_notify по незахендшейкенной
            // сессии), s_head/s_body остаются nullptr - следующий accept
            // начнет с чистого состояния
            s_head = (uint8_t*)malloc(CALIB_HEAD_MAX + 1);
            s_body = (uint8_t*)malloc(CALIB_BODY_MAX + 1);
            if (s_head == nullptr || s_body == nullptr) {
                Serial.printf("[calib] буферы сессии не выделены: "
                              "freeHeap=%u\n",
                              (unsigned)ESP.getFreeHeap());
                free(s_head);
                free(s_body);
                s_head = nullptr;
                s_body = nullptr;
                close(fd);
                s_clientFd = -1;
                mbedtls_ssl_free(&s_ssl);
                return;
            }
            s_headLen = 0;
            s_headDone = false;
            s_bodyLen = 0;
            s_bodyNeed = 0;
            s_closeAfter = false;
            s_state = Sess::Handshake;
            s_stateMs = millis();
            Serial.println("[calib] клиент подключился");
            return;
        }
        case Sess::Handshake: {
            const int r = mbedtls_ssl_handshake(&s_ssl);
            if (r == 0) {
                Serial.printf("[calib] хендшейк завершен: %s\n",
                              mbedtls_ssl_get_ciphersuite(&s_ssl));
                logHeap("handshake");
                s_state = Sess::Read;
                s_stateMs = millis();
                return;
            }
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if ((millis() - s_stateMs) > CALIB_HANDSHAKE_TIMEOUT_MS) {
                    closeSession("таймаут хендшейка");
                }
                return;
            }
            // A11: код mbedtls в лог до закрытия сессии
            logMbed("handshake", r);
            closeSession("ошибка хендшейка");
            return;
        }
        case Sess::Read: {
            const int r = mbedtls_ssl_read(&s_ssl, s_readBuf,
                                           sizeof(s_readBuf));
            // A8: WANT_WRITE при чтении - не отказ, продолжаем опрос,
            // соединение не рвем
            if (r == MBEDTLS_ERR_SSL_WANT_READ ||
                r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if ((millis() - s_stateMs) > CALIB_HTTP_IDLE_TIMEOUT_MS) {
                    closeSession("таймаут простоя");
                }
                return;
            }
            if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ||
                r == MBEDTLS_ERR_SSL_CONN_EOF) {
                // A11: 0 и close_notify - штатное отключение без кода;
                // A6: EOF сокета из bioRecv (обрыв без close_notify) -
                // так же штатно, не ошибка чтения с кодом
                closeSession("клиент отключился");
                return;
            }
            if (r < 0) {
                // A11: прочие отказы - с кодом mbedtls в логе
                logMbed("ssl_read", r);
                closeSession("ошибка чтения");
                return;
            }
            s_stateMs = millis();
            onBytes(s_readBuf, (uint16_t)r);
            return;
        }
        case Sess::Write: {
            if (s_respPos >= s_resp.length()) {
                if (s_closeAfter) {
                    closeSession("закрытие после ответа");
                } else {
                    resetForNextRequest();
                }
                return;
            }
            const int r = mbedtls_ssl_write(
                &s_ssl, (const uint8_t*)s_resp.c_str() + s_respPos,
                s_resp.length() - s_respPos);
            if (r > 0) {
                s_respPos += (uint32_t)r;
                s_stateMs = millis();
                if (s_respPos >= s_resp.length()) {
                    if (s_closeAfter) {
                        closeSession("закрытие после ответа");
                    } else {
                        resetForNextRequest();
                    }
                }
                return;
            }
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if ((millis() - s_stateMs) > CALIB_HTTP_IDLE_TIMEOUT_MS) {
                    closeSession("таймаут записи");
                }
                return;
            }
            // A11: код mbedtls в лог до закрытия сессии
            logMbed("ssl_write", r);
            closeSession("ошибка записи");
            return;
        }
        default:
            s_state = Sess::Idle;
            return;
    }
}
