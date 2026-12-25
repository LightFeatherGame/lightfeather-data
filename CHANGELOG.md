# Changelog

All notable changes to this project are documented in this file.
Format based on [Keep a Changelog](https://keepachangelog.com/ru/1.1.0/),
versioning follows [Semantic Versioning](https://semver.org/lang/ru/).

## [1.0.0] - 2026-12-24

### Добавлено
- Типизированное хранилище на одном непрерывном arena-буфере, open-addressing хеш-индекс (FNV-1a), 16-байтные дескрипторы и CRC32C (SSE4.2 + программный fallback).
- Атомарная запись (temp → FlushFileBuffers → MoveFileExW), транзакции, слои defaults, `Compact()`, concurrent readers (`std::shared_mutex`).
- Три формата: бинарный `CDAT` v1 (опционально PackBits RLE), читаемый текстовый INI-подобный конфиг и JSON-обмен.
- Асинхронные сохранения, `Keys`/`Merge`/`GetStats`, hot-reload по mtime.

### Изменено
- Константы формата, хеша, CRC и кодеков вынесены в именованные `constexpr`; тестовые артефакты добавлены в `.gitignore`.
- Единая версия `1.0.0` в коде, CMake и документации (версия бинарного формата `CDAT` остаётся `1`).
