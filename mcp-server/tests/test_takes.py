import json
import struct

import numpy as np
import pytest

from tone3000_mcp import takes

SR = 48000


def write_wav24(path, x):
    x = np.atleast_2d(np.asarray(x, dtype=np.float64).T).T if np.ndim(x) == 1 else np.asarray(x)
    if x.ndim == 1:
        x = x[:, None]
    ch = x.shape[1]
    v = np.clip(np.round(x * (1 << 23)), -(1 << 23), (1 << 23) - 1).astype(np.int32).ravel()
    b = np.stack([v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF], axis=1).astype(np.uint8).tobytes()
    fmt = struct.pack("<HHIIHH", 1, ch, SR, SR * ch * 3, ch * 3, 24)
    data = b"RIFF" + struct.pack("<I", 4 + 8 + len(fmt) + 8 + len(b)) + b"WAVE"
    data += b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(b)) + b
    path.write_bytes(data)


def pluck(freq, dur, amp=0.4, seed=0):
    """A plucked-string-like tone: decaying harmonics, sharp attack."""
    t = np.arange(int(dur * SR)) / SR
    rng = np.random.default_rng(seed)
    x = np.zeros_like(t)
    for h in range(1, 9):
        x += np.sin(2 * np.pi * freq * h * t + rng.uniform(0, 6.28)) * np.exp(-t * (3 + 2 * h)) / h
    x *= np.minimum(1.0, t / 0.002)
    return amp * x / np.max(np.abs(x))


def make_riff(bpm=100.0, cents=20.0, bars=6):
    # A minor pentatonic, eighth notes.
    scale = [57, 60, 62, 64, 67, 69, 72, 69, 67, 64, 62, 60]
    step = 60.0 / bpm / 2
    n_notes = int(bars * 8)
    total = int((1.0 + n_notes * step + 1.0) * SR)
    x = np.zeros(total)
    for k in range(n_notes):
        midi = scale[k % len(scale)] + cents / 100.0
        f = 440.0 * 2 ** ((midi - 69) / 12)
        start = int((1.0 + k * step) * SR)
        note = pluck(f, step * 0.95, seed=k)
        x[start : start + len(note)] += note
    return x


@pytest.fixture(scope="module")
def riff_take(tmp_path_factory):
    folder = tmp_path_factory.mktemp("takes")
    dry = make_riff()
    wet = np.tanh(3 * dry) * 0.5
    write_wav24(folder / "2026-12-14 10-00-00 riff.wav", np.stack([wet, wet], axis=1))
    write_wav24(folder / "2026-12-14 10-00-00 riff DI.wav", dry)
    (folder / "2026-12-14 10-00-00 riff.json").write_text(
        json.dumps({"id": "2026-12-14 10-00-00 riff", "seconds": len(dry) / SR,
                    "rig": {"preset": "Blues", "blocks": [{"title": "Plexi", "model": "Crunch"}]}})
    )
    return folder


def test_read_wav_roundtrip(tmp_path):
    x = np.linspace(-0.9, 0.9, 1000)
    write_wav24(tmp_path / "a.wav", x)
    y, sr = takes.read_wav(tmp_path / "a.wav")
    assert sr == SR and y.shape == (1000, 1)
    assert np.max(np.abs(y[:, 0] - x)) < 1e-6


def test_list_local_takes(riff_take):
    items = takes.list_local_takes(riff_take)
    assert [i["id"] for i in items] == ["2026-12-14 10-00-00 riff"]
    card = takes.take_card(items[0])
    assert card["preset"] == "Blues" and card["tones"] == ["Plexi (Crunch)"]
    assert card["di_wav"].endswith(" DI.wav")


def test_analyze_riff(riff_take):
    item = takes.list_local_takes(riff_take)[0]
    result = takes.analyze(takes.load_take(item["wav"], item["di_wav"]))
    timing, pitch = result["timing"], result["pitch"]
    # Eighths at 100 bpm: the tempo estimate may land on 100 or a multiple.
    bpm = timing["estimated_bpm"]
    assert min(abs(bpm - b) for b in (50, 100, 200)) < 4, bpm
    assert timing["median_deviation_ms"] < 15
    assert abs(timing["onsets"] - 48) <= 4
    assert pitch["notes_detected"] >= 40
    assert 12 <= pitch["tuning_offset_cents"] <= 28
    assert pitch["key_guess"] in ("A minor", "C major")
    assert pitch["range"] == "A3 - C5"
    assert any("sharp" in h for h in result["hints"])
    assert result["rig"]["preset"] == "Blues"


def test_analyze_silence(tmp_path):
    write_wav24(tmp_path / "s.wav", np.zeros((SR * 3, 2)))
    result = takes.analyze(takes.load_take(tmp_path / "s.wav"))
    assert result["hints"] == ["Almost nothing was played in this take."]
