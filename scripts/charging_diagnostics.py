#!/usr/bin/env python3
"""Read-only BLE export of Slim's persistent diagnostic timeline."""
import argparse
import asyncio
import csv
import datetime as dt
import json
from pathlib import Path
import zlib

RX = '6e400002-b5a3-f393-e0a9-e50e24dcca9e'
TX = '6e400003-b5a3-f393-e0a9-e50e24dcca9e'
COMMAND = 0x37
EVENTS = dict(enumerate(('boot', 'watchdog', 'startup_failed', 'trial', 'confirmed',
    'rollback_requested', 'sensor_failed', 'ota_rejected', 'storage_failed',
    'i2c_failed', 'sample_failed', 'co2_context', 'recovery_result',
    'factory_reset_failed', 'sensor_power', 'qi_state', 'qi_activity',
    'battery_context', 'boot_stage', 'previous_stage', 'ble_link', 'reset_raw',
    'reboot_intent', 'trace_dropped', 'fatal', 'fatal_pc', 'fatal_lr', 'charge_status'), 1))
STAGES = {0: 'application entry', 1: 'watchdog', 2: 'LED driver', 3: 'button',
    4: 'battery', 5: 'Qi input', 6: 'LED service', 7: 'settings', 8: 'power manager',
    9: 'Bluetooth', 10: 'protocol', 11: 'sensors', 12: 'history storage',
    13: 'advertising/mode service', 14: 'initial measurement', 15: 'sensor start',
    16: 'sensor power mode', 65535: 'startup complete'}
RESET_FLAGS = {0: 'PIN', 1: 'SOFTWARE', 2: 'BROWNOUT', 3: 'POR', 4: 'WATCHDOG',
    5: 'DEBUG', 6: 'SECURITY', 7: 'LOW_POWER_WAKE', 8: 'CPU_LOCKUP', 9: 'PARITY',
    10: 'PLL', 11: 'CLOCK', 12: 'HARDWARE', 13: 'USER', 14: 'TEMPERATURE',
    15: 'BOOTLOADER', 16: 'FLASH'}


def reset_text(value):
    return '|'.join(name for bit, name in RESET_FLAGS.items() if value & (1 << bit)) or 'UNSPECIFIED (not proof of brownout)'


def describe(event, detail):
    if event == 1:
        return reset_text(detail)
    if event == 16:
        return ('detected' if detail & 1 else 'not detected') + ('; initial sample' if detail & 2 else '')
    if event == 17:
        return f'{detail >> 8} raw edges; {(detail >> 1) & 3}/3 active samples; stable={bool(detail & 1)}'
    if event == 18:
        voltage = 'unavailable' if detail & (1 << 17) else f'{detail & 65535} mV'
        return f'battery={voltage}; Qi={bool(detail & (1 << 16))}; ' + ('lockout sample' if detail & (1 << 19) else 'boot sample' if detail & (1 << 18) else 'cached up to 5s') + '; min(averaged ADC, EMA)'
    if event in (19, 20):
        return f'{STAGES.get(detail >> 16, detail >> 16)}; result={detail & 65535}'
    if event == 21:
        return ('connection failed' if detail & 0x20000 else 'connected' if detail & 0x10000 else 'disconnected') + f'; reason=0x{detail & 255:02x}'
    if event == 23:
        return {1: 'low battery recovery', 2: 'emergency button hold', 3: 'five presses on charger',
                4: 'power-on gesture', 5: 'reset preferences command', 6: 'BLE reset command'}.get(detail, f'intent {detail}')
    if event == 24:
        return f'{detail} events lost to queue overflow; timeline incomplete'
    if event == 25:
        return f'Zephyr fatal reason {detail}'
    if event == 28:
        if not detail & 0x80:
            return f'nPM status unavailable; Qi={bool(detail & 0x100)}'
        return ('nPM FAULT; ' if detail & 2 else '') + ('battery charging' if detail & 1 else 'not charging') + f'; Qi={bool(detail & 0x100)}'
    return f'0x{detail:08x}'


def decode_record(raw):
    if len(raw) != 28 or raw[0] not in (1, 2):
        raise ValueError('Unsupported diagnostic record')
    if zlib.crc32(raw[:24]) != int.from_bytes(raw[24:], 'big'):
        raise ValueError('Diagnostic record CRC mismatch')
    event = raw[1]
    detail = int.from_bytes(raw[16:20], 'big')
    reset = int.from_bytes(raw[20:24], 'big')
    return dict(sequence=int.from_bytes(raw[8:12], 'big'),
                uptime_seconds=int.from_bytes(raw[12:16], 'big') / (1000 if raw[0] == 2 else 1),
                event=EVENTS.get(event, f'unknown_{event}'), detail=detail,
                description=describe(event, detail), reset_flags=reset, reset_reason=reset_text(reset),
                version=f'{raw[2]}.{raw[3]}.{int.from_bytes(raw[4:6], "big")}',
                durable=not bool(raw[6] & 1) if raw[0] == 2 else None,
                schema=raw[0], raw_hex=raw.hex())


def request_frame(index, head):
    payload = bytes([index]) + head.to_bytes(4, 'big')
    body = bytes([255, 170, COMMAND, len(payload)]) + payload
    return body + bytes([sum(body) & 255])


class Responses:
    def __init__(self):
        self.buffer = bytearray()
        self.queue = asyncio.Queue()

    def receive(self, _sender, data):
        self.buffer.extend(data)
        while len(self.buffer) >= 5:
            if self.buffer[:2] != b'\xff\xaa':
                del self.buffer[0]
                continue
            size = self.buffer[3] + 5
            if len(self.buffer) < size:
                return
            packet = bytes(self.buffer[:size])
            if sum(packet[:-1]) & 255 != packet[-1]:
                del self.buffer[0]
                continue
            del self.buffer[:size]
            if packet[2] == COMMAND:
                self.queue.put_nowait(packet[4:-1])

    async def read(self, client, index, head):
        await client.write_gatt_char(RX, request_frame(index, head), response=True)
        payload = await asyncio.wait_for(self.queue.get(), 10)
        if len(payload) not in (8, 36) or payload[0] != 1 or payload[2] != index:
            raise ValueError('Unexpected diagnostic response')
        return payload


async def snapshot(client, responses):
    # New events can invalidate a snapshot; never silently mix generations.
    for _attempt in range(5):
        first = await responses.read(client, 0, 0)
        status, count = first[1], first[3]
        if status == 2:
            await asyncio.sleep(1)
            continue
        if status == 1 and count == 0:
            return 0, []
        if status:
            raise RuntimeError(f'Journal read failed, status={status}')
        head = int.from_bytes(first[4:8], 'big')
        records = [decode_record(first[8:])]
        for index in range(1, count):
            payload = await responses.read(client, index, head)
            if payload[1] == 3:
                break
            if payload[1] or int.from_bytes(payload[4:8], 'big') != head or payload[3] != count:
                raise RuntimeError(f'Incomplete/corrupt journal at index {index}, status={payload[1]}')
            record = decode_record(payload[8:])
            if record['sequence'] != head - index:
                raise ValueError('Journal sequence mismatch')
            records.append(record)
        else:
            if records[0]['sequence'] != head:
                raise ValueError('Journal head mismatch')
            return head, list(reversed(records))
    raise RuntimeError('Journal keeps changing or is not ready; stop moving the charger and retry')


async def run(args):
    from bleak import BleakClient, BleakScanner
    found = await BleakScanner.discover(timeout=8, return_adv=True)
    if args.scan:
        for device, adv in found.values():
            name = adv.local_name or device.name or ''
            if 'airspot' in name.lower():
                print(f'{device.address}  {name}')
        return
    matches = [d for d, a in found.values() if args.device.casefold() in
               (d.address.casefold(), (a.local_name or d.name or '').casefold())]
    if len(matches) != 1:
        raise RuntimeError('Select exactly one device by its full name or address from --scan')
    device = matches[0]
    responses = Responses()
    async with BleakClient(device, timeout=20) as client:
        await client.start_notify(TX, responses.receive)
        await asyncio.sleep(1)  # Allow connection/startup events to settle.
        head, records = await snapshot(client, responses)
        await client.stop_notify(TX)
    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    report = dict(device=device.address, name=device.name, label=args.label,
                  exported_at=dt.datetime.now(dt.timezone.utc).isoformat(), head=head,
                  warnings=['Ring contains newest events only; export after each short test.',
                            'Uptime restarts each boot; raw reset event marks application entry.',
                            'No brownout classification or RECT/OUT/MCU rail voltage measurement.',
                            'Queued events and retained RAM may be lost on abrupt power loss.'], records=records)
    output.write_text(json.dumps(report, indent=2) + '\n')
    csv_path = output.with_suffix('.csv')
    if records:
        with csv_path.open('w', newline='') as stream:
            writer = csv.DictWriter(stream, fieldnames=list(records[0]))
            writer.writeheader()
            writer.writerows(records)
    for record in records:
        print(f"{record['sequence']:6} {record['uptime_seconds']:10.3f}s {record['event']:20} {record['description']}" +
              (' [NOT DURABLE]' if record['durable'] is False else ''))
    print(f'Saved {len(records)} events to {output}' + (f' and {csv_path}' if records else ''))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--scan', action='store_true')
    group.add_argument('--device', help='Exact advertised name or BLE address/UUID')
    parser.add_argument('--output', default='charging-diagnostics.json')
    parser.add_argument('--label', default='', help='Charger, enclosure and experiment notes')
    args = parser.parse_args()
    try:
        asyncio.run(run(args))
    except (RuntimeError, ValueError, TimeoutError, OSError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
