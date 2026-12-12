import asyncio
import importlib.util
from pathlib import Path
import unittest
import zlib

path = Path(__file__).resolve().parents[1] / 'scripts/charging_diagnostics.py'
spec = importlib.util.spec_from_file_location('charging_export', path)
export = importlib.util.module_from_spec(spec)
spec.loader.exec_module(export)


def record(seq=1, event=16, detail=1, schema=2, durable=True):
    raw = bytearray([schema,event,0,22,0,10,0 if durable else 1,0])
    raw += seq.to_bytes(4,'big') + (1234).to_bytes(4,'big')
    raw += detail.to_bytes(4,'big') + (16).to_bytes(4,'big')
    return raw + zlib.crc32(raw).to_bytes(4,'big')


def payload(index,head,count=2,status=0):
    return bytes([1,status,index,count])+head.to_bytes(4,'big')+(record(head-index) if not status else b'')


class ExportTests(unittest.TestCase):
    def test_schema_crc_and_durability(self):
        self.assertEqual(export.decode_record(record())['uptime_seconds'],1.234)
        self.assertEqual(export.decode_record(record(schema=1))['uptime_seconds'],1234)
        self.assertFalse(export.decode_record(record(durable=False))['durable'])
        self.assertEqual(export.decode_record(record())['reset_reason'],'WATCHDOG')
        bad=record();bad[16]^=1
        with self.assertRaises(ValueError): export.decode_record(bad)
        self.assertIn('not proof',export.reset_text(0))

    def test_split_and_concatenated_notifications(self):
        responses=export.Responses()
        p=payload(0,2)
        packet=bytes([255,170,0x37,len(p)])+p
        packet+=bytes([sum(packet)&255])
        responses.receive(None, b'garbage'+packet[:4])
        self.assertTrue(responses.queue.empty())
        responses.receive(None, packet[4:20])
        responses.receive(None, packet[20:]+packet)
        self.assertEqual(responses.queue.get_nowait(),p)
        self.assertEqual(responses.queue.get_nowait(),p)

    def test_snapshot_retries_changed_head(self):
        class Replies:
            def __init__(self): self.replies=iter([payload(0,2),payload(1,3,status=3),payload(0,3),payload(1,3)])
            async def read(self,*args): return next(self.replies)
        head,records=asyncio.run(export.snapshot(None,Replies()))
        self.assertEqual(head,3)
        self.assertEqual([r['sequence'] for r in records],[2,3])

    def test_corrupt_slot_fails_instead_of_silent_partial_export(self):
        class Replies:
            def __init__(self): self.replies=iter([payload(0,2),payload(1,2,status=4)])
            async def read(self,*args): return next(self.replies)
        with self.assertRaises(RuntimeError): asyncio.run(export.snapshot(None,Replies()))

    def test_request_is_read_only_and_has_correct_checksum(self):
        frame=export.request_frame(4,123)
        self.assertEqual(frame[2],0x37)
        self.assertEqual(frame[4],4)
        self.assertEqual(int.from_bytes(frame[5:9],'big'),123)
        self.assertEqual(sum(frame[:-1])&255,frame[-1])


if __name__=='__main__': unittest.main()
