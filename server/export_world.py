"""Capture a native NetFrame from a local built-in gateway into a new Marshal v4 save.

Requires the same schema and native frame size. Never migrate from browser
packets: terrain may span packets and entity records omit simulation fields.

Example:
  LD_LIBRARY_PATH=build/sdk/src build/room-env/bin/python server/export_world.py \
      --url ws://127.0.0.1:8787/play/delve/room \
      --origin https://delve.mihai-safta.dev \
      --out /path/to/world.marshal
"""
import argparse
import asyncio
import ctypes as c
import ipaddress
import sys
from pathlib import Path
from urllib.parse import urlsplit
from aiohttp import ClientSession, ClientTimeout, WSMsgType

build = Path(__file__).resolve().parents[1] / 'build'
room = c.CDLL(str(build / 'room.so'))
room.room_schema.restype = c.c_uint32
room.room_frame_size.restype = c.c_uint32
room.room_export_save_from_frame.argtypes = [c.c_char_p, c.c_void_p, c.c_uint32]
room.room_export_save_from_frame.restype = c.c_int


async def export_world(ws_url: str, origin: str, out_path: Path, timeout: float) -> None:
    if not ipaddress.ip_address(urlsplit(ws_url).hostname or '').is_loopback:
        raise ValueError('Export requires a numeric loopback address')
    frame_size = room.room_frame_size()
    proto = f'delve-export-{room.room_schema()}-{frame_size}'
    headers = {'Origin': origin, 'X-Delve-Export': '1'}
    async with ClientSession(timeout=ClientTimeout(total=timeout)) as session:
        async with session.ws_connect(ws_url, protocols=[proto], headers=headers,
                                      max_msg_size=frame_size + 1) as ws:
            if ws.protocol != proto:
                raise RuntimeError('Gateway did not negotiate the native export schema')
            msg = await asyncio.wait_for(ws.receive(), timeout=timeout)
            if msg.type != WSMsgType.BINARY or len(msg.data) != frame_size:
                raise RuntimeError(f'Expected exactly one {frame_size}-byte native NetFrame')
            frame = msg.data

    out_resolved = str(out_path.resolve())
    if not room.room_export_save_from_frame(out_resolved.encode(), frame, len(frame)):
        raise RuntimeError(f'Failed to export Marshal save to {out_resolved}')
    print(f'Exported validated full-world snapshot ({frame_size} B) -> {out_resolved}', file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', required=True, help='WebSocket URL, e.g. ws://127.0.0.1:8787/play/delve/room')
    parser.add_argument('--origin', required=True, help='Allowed Origin header for the gateway')
    parser.add_argument('--out', required=True, help='Destination Marshal v4 save path (must not exist)')
    parser.add_argument('--timeout', type=float, default=10.0)
    args = parser.parse_args()
    asyncio.run(export_world(args.url, args.origin, Path(args.out), args.timeout))


if __name__ == '__main__':
    main()
