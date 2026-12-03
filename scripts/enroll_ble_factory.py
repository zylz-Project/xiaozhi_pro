#!/usr/bin/env python3
"""Enroll a USB-connected WZH device for Audio Hub BLE commissioning."""

import argparse
from importlib.metadata import PackageNotFoundError, version
from importlib.util import module_from_spec, spec_from_file_location
import json
import os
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


def read_factory_secret(contents: bytes) -> str | None:
    """Read a verified credential from the dedicated, unencrypted factory NVS."""
    if len(contents) != FACTORY_NVS_SIZE:
        raise ValueError('设备蓝牙登记分区读取不完整')
    if contents == b'\xff' * FACTORY_NVS_SIZE:
        return None

    sdk_path = os.environ.get('IDF_PATH')
    parser = (Path(sdk_path) / 'components/nvs_flash/nvs_partition_tool/nvs_parser.py'
              if sdk_path else None)
    if parser is None or not parser.is_file():
        raise ValueError('请在 ESP-IDF 环境下恢复蓝牙登记')
    spec = spec_from_file_location('wzh_idf_nvs_parser', parser)
    nvs = module_from_spec(spec)
    spec.loader.exec_module(nvs)

    def require(condition):
        if not condition:
            raise ValueError('蓝牙登记分区格式异常，请使用有效的出厂登记备份')

    partition = nvs.NVS_Partition('wzh_factory', bytearray(contents))
    written = []
    for page in partition.pages:
        if page.is_empty:
            raw = contents[page.start_address:page.start_address + nvs.nvs_const.page_size]
            require(raw == b'\xff' * nvs.nvs_const.page_size)
            continue
        header = page.header
        require(header['status'] in ('Active', 'Full') and header['version'] in (1, 2)
                and header['crc']['original'] == header['crc']['computed'])
        for entry in page.entries:
            if entry.state == 'Erased' or (entry.state == 'Empty' and entry.is_empty):
                continue
            meta = entry.metadata
            require(entry.state == 'Written' and meta['crc']['original'] == meta['crc']['computed']
                    and meta['span'] == 1 + len(entry.children)
                    and all(child.state == 'Written' for child in entry.children))
            written.append(entry)
    if not written:
        return None   # NVS can have an initialized header before enrollment.

    namespaces = [entry for entry in written if entry.metadata['namespace'] == 0]
    require(len(namespaces) == 1 and namespaces[0].key == 'wzh_ble'
            and namespaces[0].metadata['type'] == 'uint8_t')
    namespace = namespaces[0].data['value']
    require(0 < namespace < 0xff)
    parts = {}
    for entry in written:
        if entry is namespaces[0]:
            continue
        kind = entry.metadata['type']
        require(entry.metadata['namespace'] == namespace)
        if entry.key == 'done':
            require(kind == 'uint8_t' and entry.data['value'] in (0, 1))
        else:
            require(entry.key == 'secret' and kind in ('blob', 'blob_data', 'blob_index')
                    and kind not in parts)
            parts[kind] = entry
    if not parts:
        return None
    if set(parts) == {'blob'}:
        data = parts['blob']
    else:
        require(set(parts) == {'blob_data', 'blob_index'})
        index, data = parts['blob_index'], parts['blob_data']
        require(index.data['value'] == [32, 1, data.metadata['chunk_index']])
    crc = data.metadata['crc']
    require(data.data['size'] == 32 and len(data.children) == 1
            and crc['data_original'] == crc['data_computed'])
    return data.children[0].raw.hex()


def choose_secret(registry: dict, mac: str, product: str, device_secret: str | None) -> str:
    if mac not in registry:
        return device_secret or secrets.token_hex(32)
    known = registry[mac]
    if not isinstance(known, dict) or known.get('product') != product:
        raise ValueError('设备已登记到其他型号或当前凭据文件缺少此设备的记录')
    secret = known.get('secret')
    if not isinstance(secret, str) or not re.fullmatch(r'[0-9a-fA-F]{64}', secret):
        raise ValueError('设备凭据记录格式错误')
    secret = secret.lower()
    if device_secret is not None and device_secret != secret:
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
        device_secret = read_factory_secret(current.read_bytes())
        secret = choose_secret(registry, mac, product, device_secret)
        if mac not in registry:
            # Save before syncing or writing so retries use the same credential.
            registry[mac] = {'product': product, 'secret': secret}
            save_registry(registry_path, registry)
        if sync:
            sync_registration(mac, product, secret)
        if device_secret is not None and not reopen:
            return mac
        csv.write_text('key,type,encoding,value\nwzh_ble,namespace,,\n'
                       f'secret,data,hex2bin,{secret}\ndone,data,u8,0\n', encoding='ascii')
        subprocess.run([sys.executable, '-m', 'esp_idf_nvs_partition_gen', 'generate',
                        str(csv), str(image), hex(FACTORY_NVS_SIZE)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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
    print(f'{variant} {mac} 已同步 Audio Hub 蓝牙登记。' if args.sync
          else f'{variant} {mac} 蓝牙登记完成。')
    return 0


if __name__ == '__main__':
    sys.exit(main())
