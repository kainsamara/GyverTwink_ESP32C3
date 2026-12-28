# Сборка артефакта gyvertwink для веб-прошивки: PlatformIO через uv,
# проверка размера esptool-образом против слота app0/app1 (1966080
# байт разметки gyvertwink_ota.csv), копирование firmware.bin в
# dist\GTwinkle-<версия>.bin. Прошивание - вручную через веб-морду
# (Настройки -> Обновление прошивки).
# Запуск: powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build_ota.ps1
# Повторная сборка той же версии перезаписывает артефакт.

$ErrorActionPreference = 'Stop'

function Fail([string]$msg) {
    Write-Host $msg -ForegroundColor Red
    exit 1
}

# Корень проекта - родительская папка скрипта (нужен platformio.ini)
$root = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $root

# PlatformIO ТОЛЬКО через uv: так закреплено в AGENTS.md (раздел
# "Команды"). pio.exe из профиля не контролируется проектом, uv-окружение
# фиксирует версию platformio==6.2.0 и ничего не ставит в систему.
$pioRun = @('run', '--no-project', '--python', '3.11', '--with', 'platformio==6.2.0',
            '--', 'python', '-m', 'platformio', 'run', '-e', 'gyvertwink')

if (-not (Get-Command uv -ErrorAction SilentlyContinue)) {
    Fail 'uv не найден в PATH: см. раздел "Команды" в AGENTS.md'
}

# Единственный источник размера слота app0/app1 - разметка
# gyvertwink_ota.csv (0x1E0000 = 1966080). При правке разметки обновить
# значение здесь и в AGENTS.md (лимит в разделе Команды).
$appLimit = 1966080

# Сборка единственного окружения gyvertwink
Write-Host 'Сборка: uv -> python -m platformio run -e gyvertwink'
& uv @pioRun
if ($LASTEXITCODE -ne 0) {
    Fail "platformio run завершился с кодом $LASTEXITCODE"
}

# Версия прошивки из src\config.h (constexpr const char* FW_VERSION)
$cfgPath = Join-Path $root 'src\config.h'
$cfgText = Get-Content -LiteralPath $cfgPath -Raw
if ($cfgText -notmatch '(?m)^\s*constexpr\s+const\s+char\*\s*FW_VERSION\s*=\s*"([^"]+)"') {
    Fail "FW_VERSION не найден в $cfgPath"
}
$version = $Matches[1]
Write-Host "Версия прошивки: $version"

# Собранный бинарник
$binPath = Join-Path $root '.pio\build\gyvertwink\firmware.bin'
if (-not (Test-Path -LiteralPath $binPath)) {
    Fail "Собранный firmware.bin не найден: $binPath"
}

# dist\ хранит только артефакты
$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force -Path $dist | Out-Null

# Фактический размер прошивки - esptool elf2image: PIO-процент на этой
# машине ненадежен (checkprogsize падает, см. AGENTS.md). Временный
# check-файл кладется в dist\ и удаляется сразу после сравнения.
$elfPath = Join-Path $root '.pio\build\gyvertwink\firmware.elf'
$checkPath = Join-Path $dist 'check_ota.bin'
& uv @('run', '--no-project', '--python', '3.11', '--with', 'esptool', '--',
       'python', '-m', 'esptool', '--chip', 'esp32c3', 'elf2image', $elfPath,
       '-o', $checkPath)
if ($LASTEXITCODE -ne 0) {
    if (Test-Path -LiteralPath $checkPath) {
        Remove-Item -LiteralPath $checkPath -Force
    }
    Fail "esptool elf2image завершился с кодом $LASTEXITCODE"
}

$size = (Get-Item -LiteralPath $checkPath).Length
Remove-Item -LiteralPath $checkPath -Force
if ($size -ge $appLimit) {
    Fail ("Образ {0} байт не влезает в слот app0/app1 ({1} байт)" -f $size, $appLimit)
}

# Страховка соответствия артефакта: первичный чек размера - esptool-образ
# выше; здесь дополнительно сверяем сам PIO firmware.bin, который уйдет
# в dist\ (расхождение с esptool-образом = что-то не так).
$binSize = (Get-Item -LiteralPath $binPath).Length
if ($binSize -ge $appLimit) {
    Fail ("PIO firmware.bin {0} байт не влезает в слот app0/app1 ({1} байт)" -f $binSize, $appLimit)
}

# Артефакт: firmware.bin с версией в имени, без метки времени.
# Повторная сборка той же версии перезаписывает файл.
$dst = Join-Path $dist ('GTwinkle-{0}.bin' -f $version)
Copy-Item -LiteralPath $binPath -Destination $dst -Force

Write-Host ('Артефакт: {0}' -f $dst)
Write-Host ('Размер прошивки: {0} байт ({1:N0} КБ), лимит слота {2} байт' -f $size, ($size / 1KB), $appLimit)

# Манифест прослеживаемости: рядом с артефактом пишется
# dist\GTwinkle-<версия>.txt - имя артефакта, версия, SHA256, размер,
# git HEAD. Только после успешной сборки и обеих проверок размера:
# на неудаче манифеста нет. HEAD - информационная метка, рабочая
# версия может быть не закоммичена. make.cmd не трогаем: он
# делегирует сюда.
$dstName = Split-Path -Leaf $dst
$sha = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash
$gitHead = ''
if (Get-Command git -ErrorAction SilentlyContinue) {
    # Без редиректа stderr: в сломанном репозитории git напишет в
    # консоль и вернет ненулевой код - это не ошибка сборки
    $out = & git rev-parse --short HEAD
    if ($LASTEXITCODE -eq 0 -and $out) {
        $gitHead = "$out"
    }
}
$headLine = if ($gitHead) { $gitHead } else { 'недоступен' }
$manifest = @(
    ('Артефакт: {0}' -f $dstName),
    ('Версия: {0}' -f $version),
    ('SHA256: {0}' -f $sha),
    ('Размер: {0} байт' -f $binSize),
    ('Git HEAD: {0} (информационно: рабочая версия может быть не закоммичена)' -f $headLine)
)
$manifestPath = Join-Path $dist ('GTwinkle-{0}.txt' -f $version)
$manifest | Out-File -LiteralPath $manifestPath -Encoding utf8
$manifest | ForEach-Object { Write-Host $_ }
Write-Host ('Манифест: {0}' -f $manifestPath)
