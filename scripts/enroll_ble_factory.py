#!/usr/bin/env python3
"""Enroll a USB-connected WZH device for Audio Hub BLE commissioning."""

import argparse
from importlib.metadata import PackageNotFoundError, version
import json
from pathlib import Path
import re
import secrets
import subprocess
import sys
from tempfile import TemporaryDirectory

from wzh_factory_registry import PRODUCTS, locked_registry, save_registry
from wzh_firmware_image import (
    FACTORY_NVS_OFFSET,
    FACTORY_NVS_SIZE,
    PARTITION_TABLE_LENGTH,
    PARTITION_TABLE_OFFSET,
    app_variant,
    partition_table_bytes,
)

DEFAULT_REGISTRY = Path.home() / '.local/share/audio-hub/ble_devices.json'
STATION_KEY = Path.home() / '.ssh/wzh-audio-hub-enroll'
STATION = 'orangepi@192.168.1.111'


def built_variant(build: Path) -> str:
    config = json.loads((build / 'config/sdkconfig.json').read_text(encoding='utf-8'))
    table = (build / 'partition_table/partition-table.bin').read_bytes()
    if config.get('WZH_FACTORY_BLE') is not True or table != partition_table_bytes(True):
        raise ValueError('当前构建缺少蓝牙工位功能，请先构建对应型号')
    return app_variant((build / 'xiaozhi.bin').read_bytes())


def sync_registration(mac: str, product: str, secret: str) -> None:
    command = ['ssh', '-T', '-o', 'BatchMode=yes', '-o', 'IdentitiesOnly=yes',
               '-o', 'StrictHostKeyChecking=yes', '-o', 'ConnectTimeout=5',
               '-i', str(STATION_KEY), STATION]
    payload = json.dumps({'mac': mac, 'product': product, 'secret': secret})
    result = subprocess.run(command, input=payload, capture_output=True, text=True, timeout=12)
    if result.returncode != 0 or result.stdout.strip() != 'OK':
        detail = result.stderr.strip()
        raise ValueError('Audio Hub 登记同步失败' + (f' · {detail}' if detail else ''))


def choose_secret(registry: dict, mac: str, product: str, current: bytes, reopen: bool) -> str:
    known = registry.get(mac)
    blank = current == b'\xff' * FACTORY_NVS_SIZE
    if known is None and blank:
        return secrets.token_hex(32)
    if not isinstance(known, dict) or known.get('product') != product:
        raise ValueError('设备已登记到其他型号或当前凭据文件缺少此设备的记录')
    secret = known.get('secret')
    if not isinstance(secret, str) or not re.fullmatch(r'[0-9a-fA-F]{64}', secret):
        raise ValueError('设备凭据记录格式错误')
    if not blank and not reopen:
        raise ValueError('工位分区已有内容。若要开启新一轮配置，请显式使用 --reopen')
    if not blank and bytes.fromhex(secret) not in current:
        raise ValueError('工位分区内的凭据与登记记录不符，已停止写入')
    return secret


def enroll(port: str, baud: int, product: str, registry_path: Path, reopen: bool,
           *, sync: bool = False) -> str:
    try:
        legacy = int(version('esptool').split('.')[0]) < 5
    except PackageNotFoundError as exc:
        raise ValueError('请先激活 ESP-IDF 的 Python 环境') from exc
    read_mac, read_flash, write_flash = (('read_mac', 'read_flash', 'write_flash') if legacy
                                         else ('read-mac', 'read-flash', 'write-flash'))
    no_reset = 'no_reset' if legacy else 'no-reset'
    hard_reset = 'hard_reset' if legacy else 'hard-reset'
    cli = [sys.executable, '-m', 'esptool', '--chip', 'esp32s3', '--port', port,
           '--baud', str(baud)]
    with locked_registry(registry_path) as registry, TemporaryDirectory(prefix='wzh-ble-') as temp:
        work = Path(temp)
        output = subprocess.check_output(cli + ['--after', no_reset, read_mac], text=True)
        match = re.search(r'(?im)^\s*MAC:\s*((?:[0-9a-f]{2}:){5}[0-9a-f]{2})\s*$', output)
        if not match:
            raise ValueError('无法确认设备 MAC 地址')
        mac = match[1].replace(':', '').lower()
        table, current, csv, image = (work / name for name in
                                      ('table.bin', 'current.bin', 'seed.csv', 'factory.bin'))
        subprocess.run(cli + ['--after', no_reset, read_flash, hex(PARTITION_TABLE_OFFSET),
                              hex(PARTITION_TABLE_LENGTH), str(table)], check=True)
        if table.read_bytes() != partition_table_bytes(True):
            raise ValueError('设备缺少受支持的工位分区。请先通过 USB 烧录支持 BLE 的固件')
        subprocess.run(cli + ['--after', hard_reset, read_flash, hex(FACTORY_NVS_OFFSET),
                              hex(FACTORY_NVS_SIZE), str(current)], check=True)
        contents = current.read_bytes()
        if len(contents) != FACTORY_NVS_SIZE:
            raise ValueError('设备工位分区读取不完整')
        if sync and not reopen and contents != b'\xff' * FACTORY_NVS_SIZE:
            # A normal update leaves both the credential and the device's done flag intact.
            if mac in registry:
                secret = choose_secret(registry, mac, product, contents, reopen=True)
                sync_registration(mac, product, secret)
            else:
                print(f'{mac} 已有蓝牙工位凭据，保留原登记。')
            return mac
        secret = choose_secret(registry, mac, product, contents, reopen)
        csv.write_text('key,type,encoding,value\nwzh_ble,namespace,,\n'
                       f'secret,data,hex2bin,{secret}\ndone,data,u8,0\n', encoding='ascii')
        subprocess.run([sys.executable, '-m', 'esp_idf_nvs_partition_gen', 'generate',
                        str(csv), str(image), hex(FACTORY_NVS_SIZE)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # Persist the seed before flashing, so interrupted USB writes can be retried.
        registry[mac] = {'product': product, 'secret': secret}
        save_registry(registry_path, registry)
        # Write the factory seed only when the station already knows how to authenticate it.
        if sync:
            sync_registration(mac, product, secret)
        subprocess.run(cli + ['--after', hard_reset, write_flash,
                              hex(FACTORY_NVS_OFFSET), str(image)], check=True)
    return mac


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('variant', choices=(*PRODUCTS, 'auto'))
    parser.add_argument('--port', required=True)
    parser.add_argument('--registry', default=DEFAULT_REGISTRY, type=Path,
                        help='工位私有的 ble_devices.json')
    parser.add_argument('--build-dir', default=Path('build'), type=Path, help='自动识别型号的构建目录')
    parser.add_argument('--baud', type=int, default=460800)
    parser.add_argument('--sync', action='store_true', help='同步 Audio Hub，保留已有登记状态')
    parser.add_argument('--reopen', action='store_true', help='复用已登记的凭据并重新打开工位模式')
    args = parser.parse_args()
    if args.baud <= 0:
        parser.error('--baud 必须为正数')
    try:
        if args.sync and not STATION_KEY.is_file():
            raise ValueError('本机缺少 Audio Hub 工位同步凭据')
        variant = built_variant(args.build_dir) if args.variant == 'auto' else args.variant
        mac = enroll(args.port, args.baud, PRODUCTS[variant], args.registry, args.reopen,
                     sync=args.sync)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'登记停止：{error}', file=sys.stderr)
        return 1
    print(f'{variant} {mac} 蓝牙工位登记检查完成。')
    return 0


if __name__ == '__main__':
    sys.exit(main())
