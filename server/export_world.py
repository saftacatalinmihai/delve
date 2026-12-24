"""Capture one raw NetFrame from a running Delve gateway and export a Marshal v4 save.

Used for zero-reset carry-forward migration when cutting over an in-memory gateway
to a persistent --save world file. Refuses to overwrite an existing save file.

Example:
  LD_LIBRARY_PATH=build/sdk/src build/room-env/bin/python server/export_world.py \
      --url ws://127.0.0.1:8787/play/delve/room \
      --origin https://delve.mihai-safta.dev \
      --out /path/to/world.marshal
"""
import argparse
import asyncio
import ctypes as c
import struct
import sys
from pathlib import Path
from aiohttp import ClientSession, WSMsgType

build = Path(__file__).resolve().parents[1] / 'build'
room = c.CDLL(str(build / 'room.so'))
room.room_schema.restype = c.c_uint32
room.room_frame_size.restype = c.c_uint32
room.room_export_save_from_frame.argtypes = [c.c_char_p, c.c_void_p, c.c_uint32]
room.room_export_save_from_frame.restype = c.c_int


async def export_world(ws_url: str, origin: str, out_path: Path, timeout: float) -> None:
    schema = int(room.room_schema())
    frame_size = int(room.room_frame_size())
    proto = f'delve-{schema}'
    headers = {'Origin': origin}

    async with ClientSession() as session:
        async with session.ws_connect(ws_url, protocols=[proto], headers=headers, timeout=timeout) as ws:
            msg = await asyncio.wait_for(ws.receive(), timeout=timeout)
            if msg.type != WSMsgType.BINARY:
                raise RuntimeError(f'Expected binary keyframe, got {msg.type!r} ({msg.data!r})')
            data = msg.data
            if len(data) != frame_size + 17:
                raise RuntimeError(f'Unexpected keyframe length {len(data)} (expected {frame_size + 17})')
            ver, slot, tick, length = struct.unpack_from('<4I', data, 0)
            fmt = data[16]
            if ver != schema or length != frame_size or fmt != 0 or tick == 0 or slot == 0:
                raise RuntimeError(
                    f'Invalid keyframe header: schema=0x{ver:x} slot={slot} tick={tick} len={length} fmt={fmt}'
                )
            frame_bytes = data[17:]
            await ws.close()

    out_resolved = str(out_path.resolve())
    buf = c.create_string_buffer(frame_bytes, frame_size)
    ok = room.room_export_save_from_frame(out_resolved.encode(), c.byref(buf), frame_size)
    if not ok:
        raise RuntimeError(f'Failed to export Marshal save to {out_resolved}')
    print(f'Exported validated NetFrame (tick={tick}, {frame_size} B) -> {out_resolved}', file=sys.stderr)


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
