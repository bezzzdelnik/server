# Linux Flash: план реализации и сборки

Цель: Linux-сборка CasparCG должна исполнять те же Flash-шаблоны, что и Windows-сборка. Шаблоны пользователя — ActionScript 3. Хост `cg20.fth.*` — SWF 21 / AVM2. Совместимость нужна на уровне протокола CG, Template Host, альфа-канала, FPS и поведения producer.

Этот документ предназначен агенту, который будет собирать проект на Linux. Исходный код Linux-модуля уже лежит в ветке `feat/linux-flash`. Инструменты разработки в репозиторий не скачивались: их нужно поставить на машине сборки.

## 1. Почему выбран Adobe NPAPI 32.0.0.465

Windows-модуль встраивает `Flash.ocx` через COM/ActiveX:

- `WMode=Transparent`
- `Quality2=Best`
- `ScaleMode=2` (exact fit)
- windowless `IViewObject::Draw` в 32-bit BGRA DIB
- `CallFunction` с XML `<invoke name="Add"...>`
- события `OnFlashCall`: `DisplayedTemplate`, `OnCommand`, `Activity`, `IsEmpty`, `OnError`

На Linux официального Flash больше нет. Для 100% совместимости с AS3-шаблонами нужен тот же движок AVM2, а не эмулятор.

| Вариант | Почему не основной путь |
|---|---|
| Ruffle | Неполная поддержка AVM2, `Loader.load` / `loadBytes`, `marshallExceptions` |
| Linux projector | Самостоятельное GTK-приложение, его нельзя встроить как producer |
| Linux NPAPI 11.2 | Слишком старый для SWF 21 / AS3 |
| PPAPI | Pepper API, сложнее встроить без Chromium |
| Adobe NPAPI `libflashplayer.so` 32.0.0.465 | Тот же Player 32, что и Windows ActiveX той же линейки |

Поэтому Linux-модуль встраивает NPAPI-плагин `libflashplayer.so`.

## 2. Что уже сделано в этой ветке

1. Скачаны runtime-артефакты Adobe Flash Player 32.0.0.465 и заголовки NPAPI в `third_party/adobe-flash-linux/`.
2. Windows-модуль Flash оставлен без изменения поведения.
3. На Linux модуль Flash больше не отключён в `src/modules/CMakeLists.txt`.
4. Добавлен NPAPI-хост:
   - `src/modules/flash/producer/flash_npapi_host.*`
   - `src/modules/flash/producer/flash_producer_linux.cpp`
5. Сохранён тот же CG XML-протокол, выбор `.fth`, поиск `.ft/.ct/.swf`, буфер кадров, field doubling и флаги конфигурации.
6. Добавлены `mms.cfg`, контрольные суммы, probe и скрипт установки плагина.

Сборка и прогон на Linux в этой Windows-сессии не выполнялись. Это задача следующего агента.

## 3. Что скачано

Каталог: `third_party/adobe-flash-linux/`

| Файл | Назначение |
|---|---|
| `npapi/flash-player-npapi-32.0.0.465-release.x86_64.rpm` | Исходный NPAPI RPM |
| `npapi/libflashplayer.so` | Плагин, который загружает CasparCG |
| `npapi-sdk/*.h` | Заголовки NPAPI / NPRuntime |
| `ppapi/flash-player-ppapi-32.0.0.465-release.x86_64.rpm` | PPAPI, запасной артефакт |
| `projector/flash_player_sa_linux.x86_64.tar.gz` | Projector для ручной проверки SWF |
| `projector/flash_player_sa_linux_debug.x86_64.tar.gz` | Debug projector |
| `projector/sa/flashplayer` | Распакованный projector |
| `projector/sa_debug/flashplayerdebugger` | Распакованный debug projector |
| `mms.cfg` | Политика local playback после EOL |
| `SHA256SUMS` | Контрольные суммы |

Проверка:

```bash
cd third_party/adobe-flash-linux
sha256sum -c SHA256SUMS
file npapi/libflashplayer.so
```

Ожидается ELF 64-bit LSB shared object, x86-64.

Источники загрузки:

- NPAPI/PPAPI RPM: GitHub mirror `Coool/adobe-flash-player`
- Projector: GitHub mirror `Grubsic/Adobe-Flash-Player-Debug-Downloads-Archive`
- NPAPI headers: публичные Mozilla NPAPI headers

Официальные URL Adobe сейчас ведут на EOL-страницу. `archive.org` в среде подготовки был недоступен по DNS.

Adobe Flash Player — проприетарный runtime. CasparCG остаётся GPL. Эти бинарники нельзя считать исходниками CasparCG.

## 4. Инструменты, которые нужны для сборки

Их нет в репозитории. Их ставит агент сборки на Ubuntu LTS x86_64.

### 4.1. Базовая сборка CasparCG

Как в `BUILDING.md`:

```bash
sudo ./tools/linux/install-dependencies
sudo add-apt-repository ppa:casparcg/ppa
sudo apt-get update
sudo apt-get install casparcg-cef-api15000-dev
```

Нужны как минимум:

- `gcc` / `g++` с C++17
- `cmake` **3.28 или новее**. Ubuntu 22.04 из apt даёт 3.22, этого мало: модули требуют `cmake_minimum_required(VERSION 3.28)`
- `ninja-build` или `make`
- `pkg-config`
- `git`
- `zlib1g-dev`
- `libx11-dev`
- Boost, FFmpeg, TBB, OpenGL, SFML и остальные пакеты из `tools/linux/install-dependencies`

Если системный CMake старый, поставить Kitware CMake 3.28+:

```bash
# пример для официального бинарника Kitware, не класть его в git
wget https://github.com/Kitware/CMake/releases/download/v3.28.6/cmake-3.28.6-linux-x86_64.tar.gz
```

### 4.2. Дополнительно для Flash

Уже добавлено в `tools/linux/install-dependencies`:

- `libgtk2.0-dev` — плагин Flash линкуется с GTK2
- `xvfb` — виртуальный X11 для headless-отрисовки

На Ubuntu 24.04 пакет GTK2 обычно в `universe`.

Runtime-библиотеки, без которых `dlopen(libflashplayer.so)` не взлетит:

- `libgtk2.0-0`
- `libx11-6`
- `libxt6`
- `libnss3`
- `libnspr4`
- `libcurl4` или совместимый `libcurl`
- `libfontconfig1`
- `libglib2.0-0`

Точный список зависимостей плагина:

```bash
ldd third_party/adobe-flash-linux/npapi/libflashplayer.so
```

Все `not found` нужно доустановить до запуска сервера.

### 4.3. Что не требуется

- Adobe AIR
- Visual Studio / ATL / COM
- Ruffle
- PPAPI host
- Windows `Flash.ocx`

## 5. Архитектура Linux-модуля

```
AMCP CG ADD/PLAY/STOP/NEXT/UPDATE/INVOKE
        |
        v
flash_cg_proxy          тот же XML, что на Windows
        |
        v
flash_producer          тот же буфер, FPS, empty, field doubling
        |
        v
flash_renderer          Linux-обёртка
        |
        v
flash_npapi_host        NPAPI browser stub + X11 drawable
        |
        v
libflashplayer.so       Adobe AVM2
        |
        v
Template Host .fth      ExternalInterface Add/Play/Stop/SetData/Invoke
```

Соответствие Windows → Linux:

| Windows | Linux |
|---|---|
| `Flash.ocx` | `libflashplayer.so` |
| COM `CallFunction(xml)` | NPRuntime `CallFunction(xml)` у scriptable plugin object |
| `OnFlashCall` XML | `ExternalInterface.call` → invoke window NPObject |
| `IViewObject::Draw` в DIB | windowless X11 pixmap/window + `XGetImage` → BGRA |
| `WMode=Transparent` | аргумент `wmode=transparent` |
| `ScaleMode=2` | `scale=exactfit` |
| `Quality2=Best` | `quality=best` |
| registry version | строка `32.0.0.465` |
| `UrlCreateFromPathW` | `file://` URL с percent-encoding |

Producer по-прежнему:

- включает Flash только при `configuration.flash.enabled=true`
- копирует `.fth` из initial folder в template folder
- выбирает host по `configuration.template-hosts` или `cg.fth.<video-mode>`
- ищет шаблон как `.ft`, затем `.ct`, затем `.swf`
- буфер: `configuration.flash.buffer-depth`, иначе 4 при fps>30, иначе 2
- если flash fps ≈ channel fps / 2, кадр дублируется
- `call("?")` возвращает `1`, если renderer запущен

## 6. Совместимость с Windows: обязательный чеклист

Сборка считается успешной только если Linux проходит те же сценарии, что Windows, на тех же шаблонах.

1. `casparcg.config`: `flash.enabled=true`, корректные `template-path` и video mode.
2. Рядом с бинарником лежит `libflashplayer.so` либо задан `CASPARCG_FLASH_PLUGIN`.
3. Установлен `mms.cfg`.
4. Есть X11: реальный `DISPLAY` или Xvfb с глубиной 32.
5. `CG ADD` поднимает Template Host и шаблон `.ft`.
6. `CG UPDATE`, `CG PLAY`, `CG STOP`, `CG NEXT`, `CG INVOKE` дают тот же результат, что Windows.
7. Прозрачный фон: альфа вокруг графики, без чёрного прямоугольника.
8. Разрешение совпадает с host width/height, включая square pixels interlaced-режимов.
9. Пустой слой после последнего шаблона останавливает renderer, как `IsEmpty` на Windows.
10. Повторный `CG ADD` после empty снова поднимает host.
11. `.swf` из media folder играет через Flash producer.
12. Два канала с Flash не ломают друг друга. Инициализация host сериализуется тем же global mutex.
13. Логи содержат те же классы сообщений: command / activity / error / empty.

Эталонные шаблоны для проверки — пользовательские AS3 `.ft` и host `cg20.fth.*`. Projector можно использовать только чтобы убедиться, что сам SWF живой:

```bash
third_party/adobe-flash-linux/projector/sa/flashplayer template/cg20.fth.1080p5000
```

## 7. Runtime перед запуском

```bash
# GTK2 + Xvfb уже должны быть установлены
sudo mkdir -p /etc/adobe
sudo cp third_party/adobe-flash-linux/mms.cfg /etc/adobe/mms.cfg
# либо пользовательский вариант:
mkdir -p ~/.adobe
cp third_party/adobe-flash-linux/mms.cfg ~/.adobe/mms.cfg

# headless
Xvfb :99 -screen 0 1920x1080x32 -ac +extension GLX +render -noreset &
export DISPLAY=:99

# плагин рядом с сервером
./tools/linux/install-flash-plugin.sh /path/to/casparcg/bin
export CASPARCG_FLASH_PLUGIN=/path/to/casparcg/bin/libflashplayer.so
```

Быстрая проверка, что плагин вообще грузится:

```bash
g++ -std=c++17 -O2 tools/linux/flash_probe.cpp -ldl -o flash_probe
./flash_probe third_party/adobe-flash-linux/npapi/libflashplayer.so
```

Ожидается MIME description Flash Player.

## 8. Сборка сервера

```bash
git checkout feat/linux-flash
sudo ./tools/linux/install-dependencies
# CMake >= 3.28, CEF PPA — как в BUILDING.md

mkdir -p build && cd build
cmake ../src -DENABLE_FLASH=ON -DENABLE_HTML=ON
cmake --build . --parallel
cmake --install . --prefix ../staging
```

CMake на Linux:

- включает `src/modules/flash`
- компилирует `flash_producer_linux.cpp` и `flash_npapi_host.cpp`
- линкует `libdl`, `libX11`, zlib
- копирует `libflashplayer.so` в install prefix, если файл есть в `third_party`

Отключить модуль: `-DENABLE_FLASH=OFF`.

Windows-сборка этой ветки должна остаться прежней: по-прежнему MSVC + `Flash.ocx`.

## 9. Порядок отладки для агента сборки

Идти строго сверху вниз. Не переписывать протокол CG, пока не доказано, что сломан именно NPAPI host.

1. `sha256sum -c third_party/adobe-flash-linux/SHA256SUMS`
2. Поставить CMake 3.28+, зависимости CasparCG, GTK2, Xvfb, zlib, X11 headers.
3. `ldd libflashplayer.so` — закрыть все `not found`.
4. Собрать и запустить `flash_probe`.
5. Собрать CasparCG. Если `-Werror` ругается на Linux Flash sources, править только предупреждения компилятора, не меняя Windows-файлы без нужды.
6. Поднять Xvfb 32-bit, выставить `DISPLAY`, положить `mms.cfg`.
7. Запустить сервер с `flash.enabled=true`.
8. Проверить загрузку `.fth`. Если plugin не стартует, смотреть лог `Failed to load Adobe Flash NPAPI plugin` / `Failed to open X11 display`.
9. `CG ADD` тестового `.ft`. Если host не вызывает `OnCommand`/`Activity`, проверить NPRuntime `CallFunction` и window NPObject.
10. Снять кадр и проверить альфу. Если фон чёрный, проверить 32-bit visual и `wmode=transparent`.
11. Прогнать полный CG-сценарий из раздела 6 на тех же шаблонах, что Windows.
12. Только после этого считать Linux Flash совместимым.

Известные места, которые почти наверняка потребуют правки уже на живом Linux:

- Flash может отказаться от windowless pixmap и потребовать настоящий X window. Host уже умеет оба drawable, но plugin может выбрать windowed mode.
- Для альфы нужен 32-bit TrueColor visual. На 24-bit экране прозрачность будет хуже Windows.
- После 2021-01-12 plugin блокирует ролики без `mms.cfg`.
- `CallFunction` должен вернуть XML. Если plugin object не экспортирует `CallFunction`, host делает fallback на разбор XML и прямой invoke `Add`/`Play`/`Stop`.
- FPS берётся из интервала `NPN_ScheduleTimer`. Пока таймер не пришёл, producer не должен зависать.
- NPAPI plugin рассчитан на GTK2. Без `gtk_init` часть сборок Flash не создаёт instance.

## 10. Конфигурация сервера

Минимальный фрагмент `casparcg.config`:

```xml
<configuration>
  <flash>
    <enabled>true</enabled>
    <buffer-depth>4</buffer-depth>
  </flash>
  <paths>
    <template-path>template/</template-path>
  </paths>
</configuration>
```

Опционально:

```xml
<template-hosts>
  <template-host>
    <video-mode>1080p5000</video-mode>
    <filename>cg20.fth.1080p5000</filename>
    <width>1920</width>
    <height>1080</height>
  </template-host>
</template-hosts>
```

Если `template-hosts` нет, сервер ищет файл с расширением `.<video-mode>` в template folder, иначе берёт `cg.fth`.

## 11. Что агенту сборки менять не нужно

- Windows `FlashAxContainer` / `flash_producer.cpp`
- AMCP CG команды
- формат XML invoke
- пользовательские `.ft` / `.fth`
- GPU/NDI/Vulkan ветки, не относящиеся к Flash

Если Linux-сборка Flash не проходит чеклист раздела 6, править нужно NPAPI host, X11 capture, plugin load и `mms.cfg`, сохраняя Windows-поведение эталоном.

## 12. Критерий готовности

Работа закрыта, когда на Linux x86_64:

1. Сервер собирается с `ENABLE_FLASH=ON`.
2. Windows-сборка этой же ветки не сломана.
3. Те же AS3-шаблоны, что работают на Windows, проходят CG ADD/UPDATE/PLAY/STOP/NEXT/INVOKE.
4. Картинка имеет корректный размер и альфа-канал.
5. Empty/ready/FPS/buffer ведут себя как Windows producer.
