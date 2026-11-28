#!/usr/bin/env python3
"""Flash a prebuilt WZH release over USB, with optional factory enrollment."""

import argparse
import subprocess
import sys
from importlib.metadata import PackageNotFoundError, version
from pathlib import Path
from tempfile import TemporaryDirectory

from wzh_firmware_image import (
    APP_OFFSET,
    ASSETS_OFFSET,
    OTADATA_OFFSET,
    PARTITION_TABLE_OFFSET,
    VARIANTS,
    FirmwareImage,
    partition_table_bytes,
    read_firmware,
)


RELEASES = Path(__file__).resolve().parent.parent / 'releases'


def latest_archive(releases: Path, variant: str) -> Path:
    archives = [path for path in releases.rglob(f'v*_{variant}.zip') if path.is_file()]
    if not archives:
        raise ValueError(f'找不到 {variant} 的固件 ZIP。请先用 build.py --zip 构建一次。')
    return max(archives, key=lambda path: (path.stat().st_mtime_ns, path.as_posix()))


def flash_firmware(firmware: FirmwareImage, port: str, baud: int, *, allow_new: bool = False) -> None:
    try:
        legacy = int(version('esptool').split('.')[0]) < 5
    except PackageNotFoundError as exc:
        raise ValueError('找不到 esptool。请使用 VS Code 的 ESP-IDF 环境运行。') from exc

    after_hard_reset = 'hard_reset' if legacy else 'hard-reset'
    after_no_reset = 'no_reset' if legacy else 'no-reset'
    read_flash = 'read_flash' if legacy else 'read-flash'
    write_flash = 'write_flash' if legacy else 'write-flash'
    esptool = [sys.executable, '-m', 'esptool', '--chip', 'esp32s3', '--port', port,
               '--baud', str(baud)]

    with TemporaryDirectory(prefix='wzh-flash-') as temporary:
        work = Path(temporary)
        device_table = work / 'device-partitions.bin'
        subprocess.run(esptool + ['--after', after_hard_reset, read_flash,
                                  hex(PARTITION_TABLE_OFFSET), hex(len(firmware.partition_table)),
                                  str(device_table)], check=True)
        current_table = device_table.read_bytes()
        old_table, factory_table = partition_table_bytes(False), partition_table_bytes(True)
        fresh = (allow_new and bool(firmware.bootloader) and
                 current_table == b'\xff' * len(firmware.partition_table))
        update_table = fresh or (current_table == old_table and firmware.partition_table == factory_table)
        compatible = {current_table, firmware.partition_table} == {old_table, factory_table}
        if current_table != firmware.partition_table and not (compatible or fresh):
            raise ValueError('设备分区表与固件包不一致，已停止烧录。新设备或旧布局需要先烧录完整固件包。')

        app = work / 'app.bin'
        assets = work / 'assets.bin'
        otadata = work / 'otadata.bin'
        app.write_bytes(firmware.app)
        assets.write_bytes(firmware.assets)
        otadata.write_bytes(firmware.otadata)
        boot = []
        if fresh:
            bootloader = work / 'bootloader.bin'
            bootloader.write_bytes(firmware.bootloader)
            boot = ['0x0', str(bootloader)]
        subprocess.run(esptool + ['--after', after_no_reset, write_flash, '-fs', 'detect', *boot,
                                  hex(APP_OFFSET), str(app), hex(ASSETS_OFFSET), str(assets)],
                       check=True)
        # The bootloader selects ota_0 after otadata is reset. Switch only after
        # esptool has written and verified the matching app and assets.
        partitions = []
        if update_table:
            new_table = work / 'factory-partitions.bin'
            new_table.write_bytes(firmware.partition_table)
            partitions = [hex(PARTITION_TABLE_OFFSET), str(new_table)]
        subprocess.run(esptool + ['--after', after_hard_reset, write_flash, *partitions,
                                  hex(OTADATA_OFFSET), str(otadata)], check=True)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('variant', choices=VARIANTS)
    parser.add_argument('--port', help='ESP-IDF 串口，例如 /dev/ttyACM0')
    parser.add_argument('--baud', type=int, default=460800)
    parser.add_argument('--archive', type=Path, help='指定固件 ZIP，默认使用 releases 中最近构建的对应型号')
    parser.add_argument('--dry-run', action='store_true', help='验证固件包，不访问串口')
    parser.add_argument('--factory-registry', type=Path, help='烧录后登记到工位私有的 ble_devices.json')
    parser.add_argument('--auto-factory', action='store_true', help='工位电脑烧录后自动登记并同步 Audio Hub')
    args = parser.parse_args(argv)
    if not args.dry_run and not args.port:
        parser.error('请先设置 ESP-IDF 串口或提供 --port')
    if args.baud <= 0:
        parser.error('烧录速率必须大于 0')

    try:
        archive = args.archive or latest_archive(RELEASES, args.variant)
        firmware = read_firmware(archive, args.variant)
        sync = False
        if args.auto_factory:
            from enroll_ble_factory import STATION_KEY

            sync = STATION_KEY.is_file()
        factory = args.factory_registry is not None or sync
        if factory and firmware.partition_table != partition_table_bytes(True):
            raise ValueError('选中的固件包缺少蓝牙工位分区')
        print(f'{args.variant} v{firmware.version} · {archive}', flush=True)
        print(f'应用 {len(firmware.app):,} B，语音资源 {len(firmware.assets):,} B', flush=True)
        if args.dry_run:
            return 0
        flash_firmware(firmware, args.port, args.baud, allow_new=factory)
        if factory:
            from enroll_ble_factory import DEFAULT_REGISTRY, PRODUCTS, enroll

            try:
                mac = enroll(args.port, args.baud, PRODUCTS[args.variant],
                             args.factory_registry or DEFAULT_REGISTRY, False, sync=sync)
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                print(f'固件已烧录，工位登记失败：{error}', file=sys.stderr)
                return 1
            print(f'{mac} 蓝牙工位登记检查完成。')
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'烧录停止：{error}', file=sys.stderr)
        return 1

    print('烧录完成，设备已重启。')
    return 0


if __name__ == '__main__':
    sys.exit(main())
