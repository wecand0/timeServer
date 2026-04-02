# DCF77 Web Monitor — настройка и использование

Веб-интерфейс для мониторинга NTP-сервера на базе DCF77/GPS.
Отдельный C++ бинарник (`dcf77_web`), работает независимо от декодера.

---

## 1. Архитектура

```
┌─────────────┐     ┌──────────────┐     ┌─────────────────┐
│  dcf77_web  │────▶│   chronyc    │────▶│     chrony      │
│  :8080      │     │   (CLI)      │     │   (NTP daemon)  │
└──────┬──────┘     └──────────────┘     └─────────────────┘
       │
       │  HTTP JSON API
       ▼
┌─────────────┐
│   Браузер   │
│  Dashboard  │
└─────────────┘
```

`dcf77_web` **не лезет** в chrony internals — парсит вывод `chronyc -c` (CSV-режим).
Декодер (`dcf77_decoder`) и web-монитор — два независимых процесса.

---

## 2. Сборка

```bash
# Все бинарники собираются одной командой
bash scripts/build-cmake.sh
```

Зависимости (нужен **vcpkg** -> https://vcpkg.io/en/):
- **cpp-httplib** — header-only HTTP server
- **spdlog** — логирование

---

## 3. Запуск

### Ручной запуск (для отладки)

```bash
./build/dcf77_web                           # :8080 на всех интерфейсах
./build/dcf77_web --port 3000               # другой порт
./build/dcf77_web --bind 127.0.0.1          # только localhost
./build/dcf77_web --port 8080 --bind 0.0.0.0  # явно (по умолчанию)
```

### Как сервис (production)

```bash
sudo bash scripts/install-systemd.sh
```

Скрипт установит и запустит `dcf77-web.service`.

Управление:
```bash
sudo systemctl status dcf77-web
sudo systemctl restart dcf77-web
journalctl -u dcf77-web -f
```

---

## 4. Доступ

Открыть в браузере:

```
http://<IP-адрес-Pi>:8080
```

Например: `http://192.168.1.50:8080`

Dashboard обновляется автоматически каждые **5 секунд**.

---

## 5. Dashboard — что показывает

### 5.1. Time Sources (таблица источников)

| Колонка | Описание |
|---------|----------|
| **S** | Статус: `*` = выбран chrony, `+` = кандидат, `?` = недоступен, `x` = falseticker |
| **Name** | Имя источника (DCF7, GPS, PPS, и т.д.) |
| **St** | Stratum (1 = прямой источник, 2+ = через другой NTP) |
| **Poll** | Интервал опроса (секунды, степень двойки) |
| **Reach** | Битовая маска последних 8 опросов (11111111 = все успешны) |
| **Last Rx** | Секунд с последнего ответа |
| **Offset** | Смещение источника от системных часов |

Цвета: зелёный = активен/кандидат, красный = недоступен/falseticker, жёлтый = не комбинируется.

### 5.2. Source Statistics

| Колонка | Описание |
|---------|----------|
| **NP** | Количество накопленных samples |
| **NR** | Количество residuals (выбросов) |
| **Span** | Временной интервал наблюдения |
| **Offset** | Текущее оценённое смещение |
| **Std Dev** | Стандартное отклонение (стабильность источника) |

### 5.3. System Clock (tracking)

| Поле | Описание |
|------|----------|
| **Reference** | Текущий выбранный источник + stratum |
| **System time** | Разница между системными часами и NTP (цель: < 1 мс) |
| **Last offset** | Смещение при последней коррекции |
| **RMS offset** | Среднеквадратичное смещение |
| **Frequency** | Drift часов в ppm (хорошо: < 10 ppm) |
| **Skew** | Нестабильность drift (чем меньше, тем стабильнее кварц) |
| **Root delay** | Задержка до Stratum 0 (для refclock ≈ 0) |
| **Root dispersion** | Рассеивание до Stratum 0 |
| **Leap** | Normal / Insert / Delete / Not synchronised |

### 5.4. DCF77 Decoder

| Поле | Описание |
|------|----------|
| **Service** | Статус systemd-сервиса (ACTIVE / INACTIVE) |
| **Running since** | Время запуска |
| **Last OK frame** | Последний успешно декодированный фрейм |
| **OK / Total frames (1h)** | Успешных / всего фреймов за час |
| **Signal quality bar** | Процент успешных фреймов (>80% = зелёный, >50% = жёлтый, <50% = красный) |

### 5.5. Кнопки управления

| Кнопка | Действие |
|--------|----------|
| **Prefer DCF77** | `chronyc prefer DCF7` — принудительно выбрать DCF77 |
| **Prefer GPS** | `chronyc prefer GPS` — принудительно выбрать GPS |
| **Prefer PPS** | `chronyc prefer PPS` — принудительно выбрать PPS |
| **Auto** | Убрать prefer со всех — chrony выберет лучший сам |

---

## 6. REST API

Все данные доступны как JSON для интеграции с внешними системами.

### GET /api/status

Все данные одним запросом (dashboard использует его):

```bash
curl -s http://pi:8080/api/status | jq .
```

```json
{
  "sources": [...],
  "tracking": {...},
  "sourcestats": [...],
  "decoder": {...}
}
```

### GET /api/sources

```bash
curl -s http://pi:8080/api/sources | jq .
```

```json
[
  {
    "name": "DCF7",
    "mode": "refclock",
    "state": "selected",
    "state_char": "*",
    "stratum": "1",
    "poll": "6",
    "reach": "377",
    "last_rx": "23",
    "offset": "+0.000004612",
    "margin": "0.004709000"
  }
]
```

### GET /api/tracking

```bash
curl -s http://pi:8080/api/tracking | jq .
```

```json
{
  "ref_id": "DCF7",
  "stratum": "1",
  "system_time": "0.000000006",
  "last_offset": "+0.000003200",
  "rms_offset": "0.000004100",
  "frequency": "-27.837",
  "skew": "4.709",
  "root_delay": "0.000000000",
  "root_dispersion": "0.000152000",
  "update_interval": "64.0",
  "leap_status": "Normal"
}
```

### GET /api/sourcestats

```bash
curl -s http://pi:8080/api/sourcestats | jq .
```

### GET /api/decoder

```bash
curl -s http://pi:8080/api/decoder | jq .
```

```json
{
  "service_state": "active",
  "uptime_since": "Sun 2026-03-23 10:00:00 MSK",
  "last_ok_frame": "...",
  "ok_frames_1h": "55",
  "total_frames_1h": "60"
}
```

### POST /api/prefer

```bash
# Предпочесть DCF77
curl -X POST http://pi:8080/api/prefer -d '{"source":"DCF7"}'

# Предпочесть GPS
curl -X POST http://pi:8080/api/prefer -d '{"source":"GPS"}'

# Убрать prefer (авто)
curl -X POST http://pi:8080/api/prefer -d '{"source":""}'
```

---

## 7. Безопасность

- Web-сервер привязан к `0.0.0.0:8080` — доступен из LAN
- **Нет аутентификации** — предназначен для доверенной локальной сети
- Для ограничения доступа: `--bind 127.0.0.1` или firewall:

```bash
# Только из подсети 192.168.1.0/24
sudo iptables -A INPUT -p tcp --dport 8080 -s 192.168.1.0/24 -j ACCEPT
sudo iptables -A INPUT -p tcp --dport 8080 -j DROP
```

- `POST /api/prefer` — валидирует имя источника (только буквы/цифры), защита от command injection
- systemd sandbox: `ProtectHome=true`, `PrivateTmp=true`, `NoNewPrivileges=true`

---

## 8. Диагностика

```bash
# Сервис не стартует?
journalctl -u dcf77-web -n 50 --no-pager

# Порт занят?
ss -tlnp | grep 8080

# chronyc не отвечает?
chronyc -c sources    # должен вернуть CSV

# API работает?
curl -v http://localhost:8080/api/tracking
```

---

## 9. Параметры запуска

| Флаг | По умолчанию | Описание |
|------|-------------|----------|
| `--port <n>` | 8080 | TCP порт |
| `--bind <addr>` | 0.0.0.0 | Адрес привязки |
| `--help`, `-h` | — | Справка |
