# Лабораторная работа 3

Демон на C рекурсивно проверяет каталог. Он считает количество файлов и контрольную сумму из пути, времени изменения и размера каждого файла.

## Сборка и запуск

```bash
make
cp monitor.conf.example monitor.conf
nano monitor.conf
./monitor_daemon monitor.conf
```

После запуска родительский процесс завершится, а демон продолжит работать в фоне. Его PID записывается в системный журнал и виден так:

```bash
pgrep -a monitor_daemon
```

Управление:

```bash
kill -HUP PID   # перечитать конфигурацию
kill -TERM PID  # штатно завершить работу
```

События пишутся в системный журнал через syslog с тегом `lab3-monitor`:

```bash
journalctl -t lab3-monitor
```

На системах с rsyslog системный журнал обычно находится в `/var/log/syslog` или `/var/log/messages`.
