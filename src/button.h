#pragma once

// Кнопка гирлянды на millis (своя реализация вместо EncButton оригинала):
// 1 клик - питание, 2 клика - следующий эффект, удержание - яркость
// (шаг BTN_BRIGHT_STEP каждые BTN_STEP_MS, направление меняется после
// отпускания - как step/releaseStep в button.ino оригинала).
namespace button {

// Настройка пина (вызывать один раз из setup)
void begin();

// Опрос и обработка событий (каждый проход loop)
void update();

}  // namespace button
