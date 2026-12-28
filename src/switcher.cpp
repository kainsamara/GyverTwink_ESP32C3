#include "switcher.h"

#include <Arduino.h>

#include "Timer.h"
#include "config.h"
#include "effects.h"
#include "mqtt.h"
#include "settings.h"
#include "state.h"

namespace switcher {

static Timer s_autoTmr(0, false);
static Timer s_offTmr(0, false);

void begin() {
    s_autoTmr.setPrd((uint32_t)cfg.prdCh * 60000ul);
    s_offTmr.setPrd((uint32_t)cfg.offTmr * 60000ul);
    if (cfg.autoCh) {
        s_autoTmr.restart();
    }
}

// Выбор следующего эффекта для АВТОСМЕНЫ. Фильтр избранного работает
// только при favCount()>0: линейный режим шагает +1 и докручивается до
// ближайшего избранного, случайный крутит random() и при промахе
// круга добирает линейно до первого избранного (U73). При
// favCount()==0 фильтра нет вовсе: линейный - ровно один шаг (раньше
// круг проверок возвращался к тому же эффекту), случайный - чистый
// random. Ручные пути (manualNext/manualPrev) фильтр не используют.
static void pickNext() {
    if (favCount() == 0) {
        // без избранного фильтровать нечего (U73)
        if (cfg.rndCh) {
            curEff = (uint8_t)random(0, EFFECT_COUNT);
        } else {
            curEff = (uint8_t)((curEff + 1) % EFFECT_COUNT);
        }
        return;
    }
    uint8_t tries = 0;
    while (true) {
        if (cfg.rndCh) {
            curEff = (uint8_t)random(0, EFFECT_COUNT);
        } else if (++curEff >= EFFECT_COUNT) {
            curEff = 0;
        }
        if (effs[curEff].fav) {
            break;
        }
        if (++tries >= EFFECT_COUNT) {
            // случайный промахнулся весь круг (линейный при
            // favCount()>0 попадает всегда): линейный добор до
            // первого избранного (U73)
            if (cfg.rndCh) {
                do {
                    if (++curEff >= EFFECT_COUNT) {
                        curEff = 0;
                    }
                } while (!effs[curEff].fav);
            }
            break;
        }
    }
}

// Общая часть ручной смены эффекта: обнуление отсчета автосмены
// (как case 6 parsing.ino) и публикация
static void manualSwitch() {
    if (cfg.autoCh) {
        s_autoTmr.restart();
    }
    mqtt().markDirty();
}

// Ручной следующий эффект (U67): безусловный шаг +1 с wrap,
// БЕЗ fav-фильтра - ручное перелистывание обязано листать все 22
// эффекта, фильтр избранного остается только автосмене (pickNext)
void manualNext() {
    curEff = (uint8_t)((curEff + 1) % EFFECT_COUNT);
    manualSwitch();
    Serial.print("[eff] переключение на ");
    Serial.println(curEff);
}

// Ручной предыдущий эффект (U67): зеркален manualNext - безусловный
// шаг -1 с wrap 0..EFFECT_COUNT-1, без fav-фильтра
void manualPrev() {
    curEff = (curEff == 0) ? (uint8_t)(EFFECT_COUNT - 1) : (uint8_t)(curEff - 1);
    manualSwitch();
    Serial.print("[eff] переключение назад на ");
    Serial.println(curEff);
}

// Число избранных эффектов (политика "минимум одна звезда", поле
// favTotal ответа /api/state)
uint8_t favCount() {
    uint8_t n = 0;
    for (uint8_t i = 0; i < EFFECT_COUNT; ++i) {
        if (effs[i].fav) {
            ++n;
        }
    }
    return n;
}

// Сеттер избранного текущего эффекта. Отказ (false): попытка снять
// последнюю звезду - политика "минимум одна звезда", состояние не
// меняется. Вызывающий отвечает за откат клиента: веб-морда -
// тост/JSON с reason, MQTT - ре-паблиш текущего значения
// (завершающий publishAll)
bool setFav(bool v) {
    if (!v && effs[curEff].fav && favCount() == 1) {
        Serial.println("[eff] отказ: нельзя снять последнюю звезду");
        return false;
    }
    effs[curEff].fav = v;
    settings::saveEffs();
    mqtt().markDirty();
    return true;
}

void restartAuto() {
    if (cfg.autoCh) {
        s_autoTmr.restart();
    }
}

void update() {
    // настало время менять эффект (готовый таймер сам стартует отсчет заново)
    if (cfg.autoCh && s_autoTmr.ready()) {
        pickNext();
        mqtt().markDirty();
        Serial.print("[eff] автосмена: ");
        Serial.println(curEff);
    }

    // таймер сна: по истечении выключаем питание (как в loop оригинала)
    if (cfg.turnOff && s_offTmr.ready()) {
        s_offTmr.stop();
        cfg.turnOff = false;
        cfg.power = false;
        effects::showBlack();
        settings::saveCfg();
        mqtt().markDirty();
        Serial.println("[eff] таймер сна: выключение");
    }
}

void setAutoCh(bool v) {
    cfg.autoCh = v;
    if (v) {
        s_autoTmr.restart();
    } else {
        s_autoTmr.stop();
    }
    settings::saveCfg();
    mqtt().markDirty();
}

void setRndCh(bool v) {
    cfg.rndCh = v;
    settings::saveCfg();
    mqtt().markDirty();
}

void setPeriod(uint16_t minutes) {
    cfg.prdCh = minutes;
    s_autoTmr.setPrd((uint32_t)minutes * 60000ul);
    if (cfg.autoCh) {
        s_autoTmr.restart();
    }
    settings::saveCfg();
    mqtt().markDirty();
}

void setTurnOff(bool v) {
    cfg.turnOff = v;
    if (v) {
        s_offTmr.restart();
    } else {
        s_offTmr.stop();
    }
    settings::saveCfg();
    mqtt().markDirty();
}

void setOffTimer(uint16_t minutes) {
    cfg.offTmr = minutes;
    s_offTmr.setPrd((uint32_t)minutes * 60000ul);
    if (cfg.turnOff) {
        s_offTmr.restart();
    }
    settings::saveCfg();
    mqtt().markDirty();
}

void onPowerOn() {
    // включение питания: отсчеты стартуют заново
    if (cfg.autoCh) {
        s_autoTmr.restart();
    }
}

}  // namespace switcher
