"""Tests for undo/redo and stroke sync.

Run from src/server:  pip install -r requirements.txt pytest && pytest -q
"""

import asyncio
import os
import struct
import tempfile

import pytest
from aiohttp.test_utils import TestClient, TestServer

os.environ.setdefault("ARCHIVE_DIR", tempfile.mkdtemp(prefix="cydraw-archive-"))
os.environ.setdefault("FIRMWARE_DIR", tempfile.mkdtemp(prefix="cydraw-fw-"))

import server  # noqa: E402

A = "dev-aaaaaaaaaaaa"
B = "dev-bbbbbbbbbbbb"


def stroke(color, *points, size=3):
    data = struct.pack("<HBH", color, size, len(points))
    for x, y in points:
        data += struct.pack("<HH", x, y)
    return data


S1, S2, S3, S4 = (stroke(c, (c % 300, 10)) for c in (1, 2, 3, 4))


def canvas():
    return [s.data for s in server.strokes]


@pytest.fixture(autouse=True)
def fresh_state(monkeypatch):
    monkeypatch.setattr(server, "UNDO_SCOPE", "device")
    server.strokes.clear()
    server.history.clear()
    server.current_gesture.clear()
    server.clients.clear()
    server.devices.clear()
    yield


def test_default_scope_is_shared():
    import importlib
    env = os.environ.pop("UNDO_SCOPE", None)
    try:
        assert importlib.reload(server).UNDO_SCOPE == "shared"
    finally:
        if env is not None:
            os.environ["UNDO_SCOPE"] = env


def test_undo_redo_own_strokes():
    server.add_stroke(A, S1)
    server.add_stroke(A, S2)
    assert server.undo(A)
    assert canvas() == [S1]
    assert server.redo(A)
    assert canvas() == [S1, S2]
    assert server.undo(A) and server.undo(A)
    assert canvas() == []
    assert not server.undo(A)


def test_long_stroke_chunks_undo_together():
    server.add_stroke(A, S1)
    server.add_stroke(A, S2)
    server.add_stroke(A, S3, continues=True)
    server.add_stroke(A, S4, continues=True)
    assert server.undo(A)
    assert canvas() == [S1]
    assert server.redo(A)
    assert canvas() == [S1, S2, S3, S4]


def test_device_scope_leaves_other_devices_alone():
    server.add_stroke(A, S1)
    server.add_stroke(B, S2)
    server.add_stroke(A, S3)
    assert server.undo(B)
    assert canvas() == [S1, S3]
    assert not server.undo(B)
    assert server.undo(A)
    assert canvas() == [S1]


def test_interleaved_chunks_from_two_devices_stay_separate():
    server.add_stroke(A, S1)
    server.add_stroke(B, S2)
    server.add_stroke(A, S3, continues=True)
    assert server.undo(A)
    assert canvas() == [S2]


def test_shared_scope_undoes_latest_from_anyone(monkeypatch):
    monkeypatch.setattr(server, "UNDO_SCOPE", "shared")
    server.add_stroke(A, S1)
    server.add_stroke(B, S2)
    assert server.undo(A)
    assert canvas() == [S1]


def test_undo_restores_a_clear_under_newer_strokes():
    server.add_stroke(A, S1)
    server.add_stroke(B, S2)
    server.clear_strokes(A)
    server.add_stroke(B, S3)
    assert server.undo(A)
    assert canvas() == [S1, S2, S3]
    assert server.redo(A)
    assert canvas() == [S3]


def test_new_stroke_drops_redo():
    server.add_stroke(A, S1)
    server.undo(A)
    server.add_stroke(A, S2)
    assert not server.redo(A)
    assert canvas() == [S2]


def test_undo_skips_strokes_someone_else_cleared():
    server.add_stroke(A, S1)
    server.clear_strokes(B)
    assert not server.undo(A)
    assert canvas() == []
    assert server.undo(B)
    assert canvas() == [S1]


def test_history_is_bounded():
    for i in range(server.HISTORY_LIMIT + 10):
        server.add_stroke(A, stroke(i, (1, 1)))
    for _ in range(server.HISTORY_LIMIT):
        assert server.undo(A)
    assert not server.undo(A)
    assert len(server.strokes) == 10


async def _recv_until_quiet(ws, timeout=0.3):
    msgs = []
    while True:
        try:
            msg = await ws.receive(timeout=timeout)
        except asyncio.TimeoutError:
            return msgs
        msgs.append(bytes(msg.data))


def test_websocket_undo_redo_resyncs_every_client():
    async def run():
        client = TestClient(TestServer(server.create_app()))
        await client.start_server()
        try:
            dev = await client.ws_connect("/ws?v=2&id=AABBCCDDEEFF", protocols=("arduino",))
            web = await client.ws_connect("/ws")
            assert await _recv_until_quiet(dev) == [bytes([server.MSG_CLEAR])]
            assert await _recv_until_quiet(web) == [bytes([server.MSG_CLEAR])]

            await dev.send_bytes(bytes([server.MSG_STROKE]) + S1)
            await dev.send_bytes(bytes([server.MSG_STROKE]) + S2)
            await dev.send_bytes(bytes([server.MSG_STROKE_CONT]) + S3)
            # Continuation chunks reach other clients as plain strokes.
            assert await _recv_until_quiet(web) == [
                bytes([server.MSG_STROKE]) + d for d in (S1, S2, S3)
            ]
            assert await _recv_until_quiet(dev) == []

            await dev.send_bytes(bytes([server.MSG_UNDO]))
            expected = [bytes([server.MSG_CLEAR]), bytes([server.MSG_STROKE]) + S1]
            assert await _recv_until_quiet(web) == expected
            assert await _recv_until_quiet(dev) == expected  # the presser redraws too
            assert canvas() == [S1]

            # History follows the device id across a reconnect.
            await dev.close()
            dev = await client.ws_connect("/ws?v=2&id=aabbccddeeff", protocols=("arduino",))
            await _recv_until_quiet(dev)
            await dev.send_bytes(bytes([server.MSG_REDO]))
            redone = [
                bytes([server.MSG_CLEAR]),
                *(bytes([server.MSG_STROKE]) + d for d in (S1, S2, S3)),
            ]
            assert await _recv_until_quiet(web) == redone
            assert await _recv_until_quiet(dev) == redone

            # A browser (no id, no strokes) has nothing to undo: no resync.
            await web.send_bytes(bytes([server.MSG_UNDO]))
            assert await _recv_until_quiet(dev) == []
            await dev.close()
            await web.close()
        finally:
            await client.close()

    asyncio.run(run())
