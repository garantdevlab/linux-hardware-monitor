# Установка LHM на ASUS G713IC

Пакет рассчитан на BIOS G713IC.329, SMC 55.75.0 и штатную сборку Ubuntu `7.0.0-43.43-generic`.

## Обновление с работающим AMDGPU

Если обновление содержит тот же модуль, установите пакет поверх текущего из каталога с загруженным файлом.

```bash
sha256sum -c garantdevlab-linux-hw-monitor-universal_0.1.0-97_amd64.deb.sha256 &&
  sudo apt install ./garantdevlab-linux-hw-monitor-universal_0.1.0-97_amd64.deb
```

При активной накладке старый `prerm` просит откат. `dpkg` запускает скрипт входящего пакета, который сверяет его контрольные суммы с установленными файлами и проверяет, что активная накладка соответствует модулю. При совпадении появляется сообщение `Continuing with the active overlay` и установка продолжается. Когда модуль уже загружен, перезапустите только LHM и проверьте `sudo lhm-renoir-amdgpu-overlay verify-loaded`.

При изменении модуля, неполном состоянии накладки или удалении пакета сначала выполните [откат](#откат). Для возврата к версии `0.1.0-23` и более ранним сборкам также нужен откат AMDGPU, поскольку их установщики требуют штатный модуль.

## Первичная установка или смена модуля

Загрузите штатное ядро `7.0.0-43-generic` и выполните команды установки из предыдущего раздела.

- Если Secure Boot отключён в UEFI и ядро допускает неподписанные модули, установщик автоматически добавит AMDGPU в initramfs без MOK.
- При включённом Secure Boot установщик использует зарегистрированный ключ Ubuntu MOK. Если ключ ещё требуется, APT выдаст сообщение со ссылкой на эту инструкцию.

После сообщения `Overlay staged in the initramfs` перезагрузитесь в то же ядро `7.0.0-43-generic` и проверьте модуль:

```bash
sudo lhm-renoir-amdgpu-overlay verify-loaded
```

Если `modinfo -n amdgpu` показывает накладку, а помощник сообщает `The loaded module is not the overlay`, сравните время загрузки с временем записи initramfs:

```bash
uptime -s
stat -c '%y %n' /boot/initrd.img-7.0.0-43-generic
```

Если initramfs записан позже загрузки, перезагрузитесь в обычный пункт `7.0.0-43-generic` и повторите `verify-loaded`. Переустановка пакета в этой ситуации не требуется.

Включите **Экспериментальные датчики** в LHM. После первого свежего кадра в группе тока CPU появятся **VDD TDC** и **SoC TDC**.

Если позже включите Secure Boot, сначала выполните откат к штатному AMDGPU по инструкции ниже. После загрузки с включённым Secure Boot активируйте подписанный модуль через `sudo lhm-renoir-amdgpu-overlay enable-auto`.

## Core VIDs

Пакет `0.1.0-40` включает `lhm-renoir-cpu-vid.service`. Служба раз в секунду считывает запрос напряжения с первого SMT-потока каждого из восьми физических ядер. Показания в вольтах появляются в секции `Core VIDs`. Проверить службу и число успешных чтений можно после установки или загрузки штатного ядра.

```bash
systemctl status lhm-renoir-cpu-vid.service --no-pager
sudo journalctl -b -u lhm-renoir-cpu-vid.service --no-pager
```

В `0.1.0-41` тот же снимок MSR даёт восемь множителей частоты ядер. Для строки «Частота шины» служба `lhm-renoir-bclk.service` читает четыре регистра FCH в режиме чтения раз в две секунды. Старый или недоступный снимок оставляет строку без числа. Проверить службу можно командой `sudo journalctl -b -u lhm-renoir-bclk.service --no-pager`.

## Если APT сообщает, что нужен MOK

На Ubuntu с установленным `shim-signed` подготовьте стандартный локальный ключ. Импорт сертификата через `mokutil` работает и на системах без DKMS.

```bash
sudo update-secureboot-policy --new-key &&
  sudo test -s /var/lib/shim-signed/mok/MOK.priv &&
  sudo mokutil --import /var/lib/shim-signed/mok/MOK.der
```

Если сертификат уже зарегистрирован, запустите `sudo lhm-renoir-amdgpu-overlay enable-auto`. Если запрошен импорт, перезагрузитесь и подтвердите **Enroll MOK** в MokManager. После возврата в `7.0.0-43-generic` выполните `sudo lhm-renoir-amdgpu-overlay enable-auto` и перезагрузитесь для загрузки подписанного модуля. Secure Boot остаётся включённым. [Документация Ubuntu по Secure Boot](https://documentation.ubuntu.com/security/security-features/platform-protections/secure-boot/)

При использовании собственного доверенного ключа подпишите копию `/usr/lib/lhm/amdgpu-renoir-stock/amdgpu.ko` с помощью `/usr/lib/lhm/amdgpu-renoir-stock/sign-file sha512 KEY CERT MODULE`. Передайте подписанный файл и его DER-сертификат команде `sudo lhm-renoir-amdgpu-overlay enable MODULE CERT`.

## Откат

```bash
sudo lhm-renoir-amdgpu-overlay disable
```

Перезагрузитесь в `7.0.0-43-generic` и проверьте, что загружен штатный AMDGPU:

```bash
sudo lhm-renoir-amdgpu-overlay verify-stock
```

Если графическая загрузка с накладкой не проходит, в GRUB отредактируйте штатный пункт. В конец строки `linux` добавьте `module_blacklist=amdgpu systemd.unit=multi-user.target`. Загрузитесь в текстовую консоль, выполните команду `disable` и снова загрузитесь обычным способом. [Руководство проверки кандидата](../../../packaging/universal/HARDWARE-ACCEPTANCE.md)
