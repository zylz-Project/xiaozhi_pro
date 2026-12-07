#!/usr/bin/env python3
"""Store a device's factory enrollment on the Audio Hub workstation."""

from contextlib import contextmanager
import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import stat
import sys
from tempfile import NamedTemporaryFile


PRODUCTS = {
    'wzh-crawlpanda': 'crawling-panda',
    'wzh-crawlpanda-zylz': 'crawling-panda',
    'wzh-tailredpanda': 'tail-wagging-panda',
    'wzh-dinosaur': 'dinosaur',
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


@contextmanager
def locked_registry(path: Path):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    lock_path = path.with_name(path.name + '.lock')
    lock_fd = os.open(lock_path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    with os.fdopen(lock_fd, 'r+b') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        yield load_registry(path)


def register(path: Path, request: dict) -> None:
    mac, product, secret = (request.get(field) for field in ('mac', 'product', 'secret'))
    if (not isinstance(mac, str) or re.fullmatch(r'[0-9a-f]{12}', mac) is None
            or product not in PRODUCTS.values()
            or not isinstance(secret, str) or re.fullmatch(r'[0-9a-fA-F]{64}', secret) is None):
        raise ValueError('工位登记数据无效')
    secret = secret.lower()
    with locked_registry(path) as registry:
        if mac in registry:
            known = registry[mac]
            if (isinstance(known, dict) and known.get('product') == product
                    and str(known.get('secret', '')).lower() == secret):
                return
            raise ValueError('该设备已在 Audio Hub 使用其他工位凭据登记')
        registry[mac] = {'product': product, 'secret': secret}
        save_registry(path, registry)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('registry', type=Path)
    args = parser.parse_args()
    try:
        raw = sys.stdin.buffer.read(513)
        if len(raw) > 512:
            raise ValueError('工位登记数据过长')
        request = json.loads(raw)
        if not isinstance(request, dict):
            raise ValueError('工位登记数据无效')
        if request == {'check': True}:
            load_registry(args.registry)
        else:
            register(args.registry, request)
    except (OSError, ValueError) as error:
        # ValueError raised by JSON parsing reports positions, never the input.
        print(f'工位登记失败：{error}', file=sys.stderr)
        return 1
    print('OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
