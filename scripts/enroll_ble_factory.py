#!/usr/bin/env python3
"""Enroll a USB-connected WZH device for Audio Hub BLE commissioning."""

import argparse
import fcntl
from importlib.metadata import PackageNotFoundError, version
import json
import os
from pathlib import Path
import re
import secrets
import stat
import subprocess
import sys
from tempfile import NamedTemporaryFile, TemporaryDirectory

from wzh_firmware_image import (
    FACTORY_NVS_OFFSET,
    FACTORY_NVS_SIZE,
    PARTITION_TABLE_LENGTH,
    PARTITION_TABLE_OFFSET,
    partition_table_bytes,
)

PRODUCTS = {
    'wzh-crawlpanda': 'crawling-panda',
    'wzh-tailredpanda': 'tail-wagging-panda',
    'wzh-dinosaur-270-servo': 'dinosaur',
}


def load_registry(path: Path) -> dict:
    try:
        info = path.lstat()
    except FileNotFoundError:
        return {}
    if not stat.S_ISREG(info.st_mode) or info.st_mode & 0o077:
        raise ValueError('凭据文件必须是仅当前用户可访问的普通文件（权限 0600）')
    data = json.loads(path.read_text(encoding='utf-8'))
    if not isinstance(data, dict):
        raise ValueError('凭据文件格式错误')
    return data


def save_registry(path: Path, data: dict) -> None:
    with NamedTemporaryFile(mode='w', encoding='utf-8', dir=path.parent,
                            prefix='.ble-devices-', delete=False) as stream:
        temporary = Path(stream.name)
        try:
            json.dump(data, stream, indent=2, sort_keys=True)
            stream.write('\n')
            stream.flush()
            os.fsync(stream.fileno())
            os.replace(temporary, path)
            directory = os.open(path.parent, os.O_DIRECTORY)
            try:
                os.fsync(directory)
            finally:
                os.close(directory)
        finally:
            temporary.unlink(missing_ok=True)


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


def enroll(port: str, baud: int, product: str, registry_path: Path, reopen: bool) -> str:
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
    registry_path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    lock_path = registry_path.with_name(registry_path.name + '.lock')
    lock_fd = os.open(lock_path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    with os.fdopen(lock_fd, 'r+b') as lock, TemporaryDirectory(prefix='wzh-ble-') as temp:
        fcntl.flock(lock, fcntl.LOCK_EX)
        registry = load_registry(registry_path)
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
        secret = choose_secret(registry, mac, product, current.read_bytes(), reopen)
        csv.write_text('key,type,encoding,value\nwzh_ble,namespace,,\n'
                       f'secret,data,hex2bin,{secret}\ndone,data,u8,0\n', encoding='ascii')
        subprocess.run([sys.executable, '-m', 'esp_idf_nvs_partition_gen', 'generate',
                        str(csv), str(image), hex(FACTORY_NVS_SIZE)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # Persist the seed before flashing, so interrupted USB writes can be retried.
        registry[mac] = {'product': product, 'secret': secret}
        save_registry(registry_path, registry)
        subprocess.run(cli + ['--after', hard_reset, write_flash,
                              hex(FACTORY_NVS_OFFSET), str(image)], check=True)
    return mac


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('variant', choices=PRODUCTS)
    parser.add_argument('--port', required=True)
    parser.add_argument('--registry', required=True, type=Path, help='工位私有的 ble_devices.json')
    parser.add_argument('--baud', type=int, default=460800)
    parser.add_argument('--reopen', action='store_true', help='复用已登记的凭据并重新打开工位模式')
    args = parser.parse_args()
    if args.baud <= 0:
        parser.error('--baud 必须为正数')
    try:
        mac = enroll(args.port, args.baud, PRODUCTS[args.variant], args.registry, args.reopen)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f'登记停止：{error}', file=sys.stderr)
        return 1
    print(f'{args.variant} {mac} 已登记，设备重启后可用蓝牙配置。')
    return 0


if __name__ == '__main__':
    sys.exit(main())
