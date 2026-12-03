"""Doubao V3 bidirectional TTS client for the host-side prompt generator."""

import json
import struct
import time
import uuid
import wave
from contextlib import contextmanager


DOCS = "https://docs.volcengine.com/docs/doubao-voice/websocket-bidirectional-streaming-v3?lang=zh"
ENDPOINT = "wss://openspeech.bytedance.com/api/v3/tts/bidirection"
RESOURCE = "seed-tts-2.0"
SAMPLE_RATE = 24000
MAX_AUDIO_BYTES = SAMPLE_RATE * 2 * 30

START_CONNECTION, FINISH_CONNECTION = 1, 2
CONNECTION_STARTED, CONNECTION_FAILED, CONNECTION_FINISHED = 50, 51, 52
START_SESSION, FINISH_SESSION, TASK_REQUEST = 100, 102, 200
SESSION_STARTED, SESSION_CANCELLED, SESSION_FINISHED, SESSION_FAILED = 150, 151, 152, 153
TTS_AUDIO = 352
JSON_FRAME, AUDIO_FRAME, ERROR_FRAME = 9, 11, 15


def request_frame(event, payload=None, session=None):
    data = json.dumps(payload or {}, ensure_ascii=False, separators=(",", ":")).encode()
    packet = bytearray(b"\x11\x14\x10\x00")
    packet.extend(struct.pack(">I", event))
    if session is not None:
        packet.extend(struct.pack(">I", len(session)))
        packet.extend(session)
    packet.extend(struct.pack(">I", len(data)))
    packet.extend(data)
    return bytes(packet)


def response_frame(raw):
    if not isinstance(raw, bytes) or len(raw) < 12 or raw[0] != 0x11:
        raise ValueError("Volcengine returned an invalid protocol frame")
    kind = raw[1] >> 4
    code, = struct.unpack_from(">I", raw, 4)
    if kind == ERROR_FRAME:
        raise ValueError(f"Volcengine TTS rejected a request (code {code})")
    if kind not in (JSON_FRAME, AUDIO_FRAME) or raw[1] & 0x0F != 4 or raw[2] & 0x0F:
        raise ValueError("Volcengine returned unsupported TTS framing")
    identifier_length, = struct.unpack_from(">I", raw, 8)
    end_of_id = 12 + identifier_length
    if identifier_length > 256 or end_of_id + 4 > len(raw):
        raise ValueError("Volcengine returned an invalid TTS identifier")
    payload_length, = struct.unpack_from(">I", raw, end_of_id)
    if end_of_id + 4 + payload_length != len(raw):
        raise ValueError("Volcengine returned a truncated TTS payload")
    return kind, code, raw[12:end_of_id], raw[end_of_id + 4:]


def receive(connection, deadline):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise ValueError("Volcengine TTS timed out")
    kind, event, identifier, payload = response_frame(connection.recv(timeout=remaining))
    if event in (CONNECTION_FAILED, SESSION_CANCELLED, SESSION_FAILED):
        reply = json.loads(payload)
        status = reply.get("status_code") if isinstance(reply, dict) else None
        suffix = f", code {status}" if type(status) is int else ""
        raise ValueError(f"Volcengine TTS session failed (event {event}{suffix})")
    return kind, event, identifier, payload


@contextmanager
def connect(api_key):
    try:
        from websockets.exceptions import InvalidStatus
        from websockets.sync.client import connect as websocket_connect
    except ImportError as error:
        raise ValueError("Install websockets for offline Volcengine synthesis") from error
    try:
        with websocket_connect(
            ENDPOINT,
            additional_headers={
                "X-Api-Key": api_key,
                "X-Api-Resource-Id": RESOURCE,
                "X-Api-Connect-Id": str(uuid.uuid4()),
            },
            max_size=1024 * 1024,
            open_timeout=10,
        ) as connection:
            connection.send(request_frame(START_CONNECTION))
            if receive(connection, time.monotonic() + 15)[1] != CONNECTION_STARTED:
                raise ValueError("Volcengine TTS did not open the connection")
            yield connection
            connection.send(request_frame(FINISH_CONNECTION))
            if receive(connection, time.monotonic() + 5)[1] != CONNECTION_FINISHED:
                raise ValueError("Volcengine TTS did not close the connection")
    except InvalidStatus as error:
        raise ValueError(f"Volcengine speech authentication failed (HTTP {error.response.status_code})") from None


def synthesize(connection, text, voice_id, output):
    session = uuid.uuid4().hex.encode("ascii")
    deadline = time.monotonic() + 45
    connection.send(request_frame(START_SESSION, {
        "event": START_SESSION,
        "namespace": "BidirectionalTTS",
        "user": {"uid": "wzh-prompt-builder"},
        "req_params": {
            "speaker": voice_id,
            "audio_params": {"format": "pcm", "sample_rate": SAMPLE_RATE},
        },
    }, session))
    _, event, identifier, _ = receive(connection, deadline)
    if event != SESSION_STARTED or identifier != session:
        raise ValueError("Volcengine TTS did not start the expected session")
    connection.send(request_frame(TASK_REQUEST, {
        "event": TASK_REQUEST,
        "namespace": "BidirectionalTTS",
        "req_params": {"text": text},
    }, session))
    connection.send(request_frame(FINISH_SESSION, session=session))
    pcm = bytearray()
    while True:
        kind, event, identifier, payload = receive(connection, deadline)
        if identifier != session:
            raise ValueError("Volcengine TTS sent audio for another session")
        if event == SESSION_FINISHED:
            result = json.loads(payload)
            if not isinstance(result, dict) or result.get("status_code", 20000000) != 20000000:
                raise ValueError("Volcengine TTS did not finish the prompt successfully")
            break
        if kind == AUDIO_FRAME and event == TTS_AUDIO:
            if len(pcm) + len(payload) > MAX_AUDIO_BYTES:
                raise ValueError("Volcengine TTS response exceeds the prompt size limit")
            pcm.extend(payload)
    if not pcm or len(pcm) % 2:
        raise ValueError("Volcengine TTS returned empty or incomplete mono PCM")
    with wave.open(str(output), "wb") as stream:
        stream.setparams((1, 2, SAMPLE_RATE, 0, "NONE", "not compressed"))
        stream.writeframes(pcm)
