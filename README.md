# Replay Buffer для Windows (прототип)

Реализация по ТЗ `Replay_Buffer_Windows_TZ.md` (редакция 1.1). Сборка: MSYS2 UCRT64
(g++ 16, CMake, Ninja, FFmpeg 9.1). `scripts/build.sh` собирает всё в `build/`.
Требуется `PATH`, включающий `C:\msys64\ucrt64\bin`.

## Что реализовано

- `src/common`: настройки JSON (атомарная запись), общий журнал квоты `SharedQuota`
  (session-local file mapping) и `BoundedFile` с резервированием allocation size до записи,
  Job Object с `KILL_ON_JOB_CLOSE` и запуск worker через suspended + `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`,
  `HotkeyManager` (F9 по умолчанию, смена без потери рабочей регистрации, `MOD_NOREPEAT`),
  событийный `ForegroundDetector` (WinEvent hooks + debounce 300 мс, без polling),
  IPC (named pipe, overlapped, JSON), манифест snapshot.
- `src/media`: D3D11 device по HMONITOR/LUID, WGC monitor capture с DXGI Desktop Duplication fallback,
  BGRA→NV12 через D3D11 Video Processor, H.264 hardware encoder через FFmpeg
  (`h264_nvenc`/`h264_amf`/`h264_qsv`, реальный пробный encode, B=0, closed GOP, forced-IDR по GOP
  проверяется по битстриму), WASAPI loopback/mic + `libswresample`, AAC-LC encoder,
  bounded MPEG-TS writer (188 байт, PAT/PMT, PES с PTS), точный экспорт в MP4 (аппаратное
  перекодирование видео, sample-accurate аудио, кастомный bounded AVIO, проверка MP4).
- `src/worker/ReplayWorker.exe`: `--capture` (CFR-цикл по QPC, кольцо TS-сегментов ~1 с,
  snapshot с pin/refcount и побайтовой копией, eviction по времени и байтам) и `--export`.
- `src/app/Replay.exe`: Win32-окно настроек, tray, первый запуск, выбор папки/профиля/клавиши/
  аудиоустройств (микрофон по умолчанию выключен), очередь до двух заявок, deferred export после
  остановки захвата, кнопка «Экспортировать сейчас», публикация `Replay_*.mp4` в выбранной папке.
- `build/GameFixture.exe`: borderless fullscreen фикстура с анимацией.
- `replay_tests.exe` — юнит-тесты common; `replay_integration.exe` — сквозной прогон
  capture → snapshot → stop → export → MP4.

## Проверено на этой машине

- `replay_probe.exe`: `h264_nvenc`, `h264_amf`, `h264_qsv` открываются и кодируют (forced IDR),
  WGC + AMF кодирование живого монитора.
- `replay_tests.exe`: `ALL TESTS PASSED`.
- `replay_integration.exe`: `INTEGRATION OK`; ffprobe готового MP4: H.264 1920x1080 239 кадров
  (~3.983 с) + AAC ~3.989 с, декодирование без ошибок, квота после экспорта освобождена.

## Не реализовано / ограничения

- Плеер и триммер (ленивый медиамодуль, In/Out, транзакционное удаление исходника) — не реализованы;
  кнопка в UI сообщает об этом.
- Быстрый GOP-aligned экспорт stream copy — не реализован (только точный).
- Компенсация дрейфа аудиочасов (swr_set_compensation), A/V калибровка, обработка 5.1 downmix
  и tablet/списка устройств — базовый вариант без drift controller.
- HDR-источники отклоняются; SDR-only.
- Нет установщика/MSIX, нет manifest PerMonitorV2 (используется системный DPI-контекст),
  нет ограниченного журнала диагностики.
- Сборка выполнена MSYS2 g++/MinGW, не MSVC (MSVC в среде отсутствует).
- Тестирование только на одной AMD-машине (RX 9070 XT); полная матрица QA-01…QA-20 не прогонялась.
- Сквозной прогон `Replay.exe` с авто-детектором в интерактивном рабочем столе не проверен:
  в сессии агента foreground принадлежит другому процессу, поэтому использован
  headless-интеграционный стенд.

## Сборка

```bash
# в MSYS2 UCRT64 bash
export PATH=/ucrt64/bin:/usr/bin:$PATH
bash scripts/build.sh
```
