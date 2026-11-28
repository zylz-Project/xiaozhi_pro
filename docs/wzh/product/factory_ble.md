# 蓝牙出厂配置

操作电脑从局域网打开 Audio Hub。香橙派用 BLE 扫描和配置附近的爬爬熊猫、摇尾小熊猫和小恐龙。设备在出厂配置阶段可以使用空白的 Wi-Fi 设置，也可以在没有 SIM 卡时写入 Key 和离线音频。

## 首次烧录和登记

1. 为设备烧录匹配型号的固件。已出厂设备升级时使用 ESP-IDF 的分段烧录或 `scripts/flash_prebuilt.py`，以保留设备 NVS。带蓝牙的分区表在现有 Flash 空档增加了 `wzh_factory`，原应用槽、资源区和 NVS 的地址一致。仅通过 OTA 更新应用的旧设备需要再通过 USB 更新分区表。
2. 在 ESP-IDF 的 Python 环境运行登记命令。型号参数可选 `wzh-crawlpanda`、`wzh-tailredpanda`、`wzh-dinosaur-270-servo`。

   ```sh
   python scripts/enroll_ble_factory.py wzh-tailredpanda \
     --port /dev/ttyACM0 --registry "$HOME/.local/share/audio-hub/ble_devices.json"
   ```

3. 将同一份 `ble_devices.json` 通过 SSH 放到 Audio Hub 的运行时数据目录，权限设为 `0600`。登记文件含每台设备的独立授权凭据，工位应维护一个统一版本并私下备份。在香橙派上直接登记时，可以把运行时数据目录作为 `--registry` 的目标。

新板可使用 VS Code 的 `WZH 量产烧录并登记蓝牙` 任务，将烧录与登记合为一次 USB 操作。命令行等效操作如下。

```sh
python scripts/flash_prebuilt.py wzh-tailredpanda \
  --port /dev/ttyACM0 --factory-registry "$HOME/.local/share/audio-hub/ble_devices.json"
```

已登记的设备开机后可被工位扫描。设备完成出厂配置并退出工位模式后，返工可用 `--reopen` 重开配置窗口。该操作复用原登记凭据。

## 批量下发

- 在 Audio Hub 打开蓝牙配置页，扫描设备，按型号和 MAC 核对后勾选同批设备。
- 选择本批任务需要的 Key、音频和 Wi-Fi。默认仅补齐未配置的 Key。写入设备的音频以型号库为准，设备校验同名文件的内容。中断后重新提交任务时，已验证一致的文件可跳过。
- 查看每台设备的结果，重试失败的设备。离线回执表示设备完成本地写入，Key 的云端可用性和 Wi-Fi 联网结果在设备正式联网后验收。

音频传输将临时占用设备的出厂配置窗口。首批样机应断开网络测试三款设备的扫描、既有 Key 保留、离线写入、文件中断重试、完成后重启以及正常对话。工位以整批完成时间和失败率评估是否需要增加蓝牙适配器或工位。

## USB 日志核对内存

NimBLE 的动态内存使用 PSRAM。音频分块写入外置 Flash，同一个 4 KiB 回读缓冲用于文件页和目录校验，优先从 PSRAM 分配。正常启动会归还可释放的蓝牙内存，并关闭工位使用的独立 NVS 分区。

完整下发前后查看 `factory start memory` 和 `factory exit memory`。记录 `internal_min`、`internal_largest` 和 `main_stack_min_free`，分别对应内部 SRAM 最低余量、最大连续块和工位主任务栈的最低余量。重启后查看 `Normal boot BLE release`，再用 `SystemInfo` 的运行日志核对 Wi-Fi 或 4G 对话时的堆内存。
