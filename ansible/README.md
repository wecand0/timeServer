# Ansible — развёртывание Stratum 1 NTP сервера

## Быстрый старт

### 1. Установить Ansible
```bash
pip install ansible   # или apt install ansible
```

### 2. Настроить инвентарь
```bash
# Отредактируй IP и пользователя
nano ansible/inventory/hosts.yml
```

### 3. Настроить SSH ключ (если ещё нет)
```bash
ssh-copy-id pi@192.168.1.100
```

### 4. Проверить подключение
```bash
cd ansible
ansible rpi -i inventory/hosts.yml -m ping
```

### 5. Запустить деплой
```bash
ansible-playbook -i inventory/hosts.yml site.yml
```

---

## Что делает плейбук

| Роль | Что настраивает |
|------|----------------|
| `common` | apt update, пакеты (chrony, gpsd, libgpiod, cmake) |
| `chrony` | Автономный chrony.conf (PPS → DCF77 → local holdover) |
| `gps` | config.txt (UART + PPS overlay), /etc/default/gpsd, gpsd → _chrony группа |
| `build` | rsync исходников на RPi, cmake + make |
| `dcf77` | Установка бинарников, systemd сервисы |

**Порядок важен**: chrony запускается до gpsd — он создаёт SOCK файлы (`/var/run/chrony.ttyAMA0.sock`) к которым gpsd потом подключается.

---

## Переменные (group_vars/rpi.yml)

| Переменная | Дефолт | Описание |
|-----------|--------|----------|
| `dcf77_gpio_chip` | `/dev/gpiochip0` | Bookworm: `/dev/gpiochip4` |
| `dcf77_gpio_line` | `17` | GPIO пин RC8000 |
| `dcf77_active_level` | `high` | RC8000 active HIGH; стандартные модули: `low` |
| `pps_gpio_pin` | `18` | GPIO пин PPS от NEO-M8T |
| `gps_uart_device` | `/dev/ttyAMA0` | PL011 UART (после disable-bt) |
| `gps_baud_rate` | `115200` | Должен совпадать с настройкой в u-center |
| `gps_nmea_offset` | `0.0` | Калибровочный offset NMEA (см. ниже) |
| `dcf77_web_port` | `8080` | Порт веб-монитора |
| `dcf77_auto_reboot` | `false` | Автоперезагрузка при изменении config.txt |

---

## Если config.txt изменился — нужна перезагрузка

Плейбук предупредит:
```
ВНИМАНИЕ: config.txt был изменён — требуется перезагрузка RPi
```

Перезагрузи вручную:
```bash
ansible rpi -i inventory/hosts.yml -m reboot -b
```

Или поставь в group_vars: `dcf77_auto_reboot: true`

---

## После деплоя — проверка

```bash
# SSH на RPi
ssh pi@192.168.1.100

# Статус сервисов
sudo systemctl status dcf77 dcf77-web

# Источники chrony (PPS должен быть со звёздочкой *)
chronyc sources -v

# Проверка PPS
sudo ppstest /dev/pps0

# gpsd видит GPS
gpsmon /dev/ttyAMA0

# Веб-монитор
curl http://192.168.1.100:8080/api/status | python3 -m json.tool
```

---

## Калибровка NMEA offset

После стабилизации PPS посмотри смещение NMEA источника:
```
chronyc sources -v
# Строка NMEA показывает offset, например +0.127s

# Обновить в group_vars/rpi.yml:
gps_nmea_offset: "0.127"

# Переделплоить только chrony
ansible-playbook -i inventory/hosts.yml site.yml --tags chrony
```

---

## Частичный деплой (теги)

```bash
# Только пересобрать и переустановить бинарники
ansible-playbook -i inventory/hosts.yml site.yml --tags build,dcf77

# Только обновить chrony.conf
ansible-playbook -i inventory/hosts.yml site.yml --tags chrony

# Только GPS настройки
ansible-playbook -i inventory/hosts.yml site.yml --tags gps
```

> Примечание: для тегов нужно добавить `tags:` в tasks. Пока теги не настроены — используй `--start-at-task`.

---

## Диагностика проблем

**gpsd не пишет в chrony SOCK:**
```bash
# Проверить группы gpsd
id gpsd   # должна быть _chrony в списке

# Переложить в группу и перезапустить
sudo usermod -a -G _chrony gpsd
sudo systemctl restart chrony && sleep 3 && sudo systemctl restart gpsd
```

**PPS не появляется в chronyc sources:**
```bash
# Проверить dtoverlay
ls /dev/pps*   # должен быть /dev/pps0

# Проверить логи
dmesg | grep pps
```

**dcf77_decoder не может открыть GPIO:**
```bash
# На Bookworm попробовать gpiochip4
# В group_vars/rpi.yml: dcf77_gpio_chip: /dev/gpiochip4
gpiodetect   # покажет все чипы
```
