"""Saved takes ("record and listen back"): find them and analyse them.

The plugin writes each take as three files in its takes folder (see
plugin/include/TakeRecorder.h):

    <id>.wav      what the player heard (processed, stereo)
    <id> DI.wav   the dry instrument (mono), the better signal for pitch/timing
    <id>.json     metadata: length, sample rate, peaks, the rig that played it

``analyze`` turns a take into numbers a coach can talk about: timing against
the estimated tempo, intonation and tuning, picking dynamics, the notes and
key, input/output levels, noise between phrases and the tone's spectral
balance, plus a list of plain-language hints. Pure numpy; nothing here talks
to the plugin.
"""

from __future__ import annotations

import json
import os
import platform
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

NOTE_NAMES = ("C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B")
DI_SUFFIX = " DI"

# ---------------------------------------------------------------------------
# Finding takes
# ---------------------------------------------------------------------------


def _windows_documents() -> Path | None:
    """The real Documents folder (it is often redirected into OneDrive)."""
    try:
        import ctypes
        from ctypes import wintypes

        class GUID(ctypes.Structure):
            _fields_ = [("d1", wintypes.DWORD), ("d2", wintypes.WORD), ("d3", wintypes.WORD), ("d4", ctypes.c_ubyte * 8)]

        # FOLDERID_Documents {FDD39AD0-238F-46AF-ADB4-6C85480369C7}
        fid = GUID(0xFDD39AD0, 0x238F, 0x46AF, (ctypes.c_ubyte * 8)(0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7))
        out = ctypes.c_wchar_p()
        if ctypes.windll.shell32.SHGetKnownFolderPath(ctypes.byref(fid), 0, None, ctypes.byref(out)) != 0:
            return None
        path = Path(out.value)
        ctypes.windll.ole32.CoTaskMemFree(out)
        return path
    except Exception:  # noqa: BLE001 - best effort, falls back to ~/Documents
        return None


def takes_dir() -> Path:
    """Mirrors TakeRecorder::takesDir (used when no plugin is running)."""
    override = os.environ.get("T3K_TAKES_DIR")
    if override:
        return Path(override)
    docs = _windows_documents() if platform.system() == "Windows" else None
    return (docs or Path.home() / "Documents") / "TONE3000" / "Takes"


def list_local_takes(folder: Path | None = None, limit: int = 50) -> list[dict]:
    folder = folder or takes_dir()
    if not folder.is_dir():
        return []
    wavs = [p for p in folder.glob("*.wav") if not p.stem.endswith(DI_SUFFIX)]
    wavs.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    out = []
    for wav in wavs[:limit]:
        item: dict[str, Any] = {"id": wav.stem, "wav": str(wav), "bytes": wav.stat().st_size}
        di = wav.with_name(wav.stem + DI_SUFFIX + ".wav")
        if di.exists():
            item["di_wav"] = str(di)
        meta = wav.with_suffix(".json")
        if meta.exists():
            item["json"] = str(meta)
            try:
                item["meta"] = json.loads(meta.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                pass
        out.append(item)
    return out


def take_card(item: dict) -> dict:
    """A compact listing entry."""
    meta = item.get("meta") or {}
    rig = meta.get("rig") or {}
    tones = [b.get("title") + (f" ({b['model']})" if b.get("model") else "") for b in rig.get("blocks") or [] if b.get("title")]
    card = {
        "id": item.get("id"),
        "seconds": meta.get("seconds"),
        "created": meta.get("created") or item.get("modified"),
        "name": meta.get("name") or None,
        "preset": rig.get("preset"),
        "tones": tones or None,
        "peak_db": meta.get("peak_db"),
        "wav": item.get("wav"),
        "di_wav": item.get("di_wav"),
    }
    return {k: v for k, v in card.items() if v not in (None, "", [])}


# ---------------------------------------------------------------------------
# WAV reading (PCM 16/24/32 and float32/64; the stdlib wave module has no float)
# ---------------------------------------------------------------------------


def read_wav(path: str | Path) -> tuple[np.ndarray, float]:
    """(samples [n, channels] float32 in -1..1, sample rate)."""
    data = Path(path).read_bytes()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError(f"{path}: not a WAV file")
    pos, fmt, body = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos : pos + 4], struct.unpack("<I", data[pos + 4 : pos + 8])[0]
        chunk = data[pos + 8 : pos + 8 + size]
        if cid == b"fmt ":
            fmt = struct.unpack("<HHIIHH", chunk[:16]) + ((struct.unpack("<H", chunk[24:26])[0],) if len(chunk) >= 26 else (None,))
        elif cid == b"data":
            body = chunk
        pos += 8 + size + (size & 1)
    if fmt is None or body is None:
        raise ValueError(f"{path}: missing fmt or data chunk")
    tag, channels, rate, _, align, bits, subtag = fmt
    if tag == 0xFFFE and subtag is not None:  # WAVE_FORMAT_EXTENSIBLE
        tag = subtag
    frames = len(body) // align
    body = body[: frames * align]
    if tag == 3:
        x = np.frombuffer(body, dtype="<f4" if bits == 32 else "<f8").astype(np.float32)
    elif tag == 1 and bits == 16:
        x = np.frombuffer(body, dtype="<i2").astype(np.float32) / 32768.0
    elif tag == 1 and bits == 24:
        b = np.frombuffer(body, dtype=np.uint8).reshape(-1, 3).astype(np.int32)
        v = b[:, 0] | (b[:, 1] << 8) | (b[:, 2] << 16)
        v = np.where(v >= 1 << 23, v - (1 << 24), v)
        x = v.astype(np.float32) / float(1 << 23)
    elif tag == 1 and bits == 32:
        x = np.frombuffer(body, dtype="<i4").astype(np.float32) / float(1 << 31)
    else:
        raise ValueError(f"{path}: unsupported WAV encoding (format {tag}, {bits} bit)")
    return x.reshape(-1, channels), float(rate)


# ---------------------------------------------------------------------------
# DSP helpers
# ---------------------------------------------------------------------------


def _db(x: np.ndarray | float, floor: float = -120.0) -> np.ndarray | float:
    return np.maximum(20.0 * np.log10(np.maximum(np.abs(x), 1e-12)), floor)


def _frame_rms(x: np.ndarray, hop: int) -> np.ndarray:
    n = len(x) // hop
    if n == 0:
        return np.zeros(0)
    return np.sqrt(np.mean(x[: n * hop].reshape(n, hop).astype(np.float64) ** 2, axis=1))


def _resample(x: np.ndarray, sr: float, target: float) -> np.ndarray:
    """Band-limit to 0.45 * target and resample (FFT low-pass + linear interp)."""
    if abs(sr - target) < 1e-6:
        return x.astype(np.float32)
    spec = np.fft.rfft(x.astype(np.float64))
    freqs = np.fft.rfftfreq(len(x), 1.0 / sr)
    spec[freqs > 0.45 * target] = 0.0
    y = np.fft.irfft(spec, len(x))
    t_new = np.arange(int(len(x) * target / sr)) / target
    return np.interp(t_new, np.arange(len(x)) / sr, y).astype(np.float32)


def _midi_name(midi: float) -> str:
    m = int(round(midi))
    return f"{NOTE_NAMES[m % 12]}{m // 12 - 1}"


# YIN pitch tracker (de Cheveigné & Kawahara 2002), vectorised per batch.
def _yin(x: np.ndarray, sr: float, hop: int, fmin: float = 65.0, fmax: float = 1400.0,
         threshold: float = 0.15) -> tuple[np.ndarray, np.ndarray]:
    tau_max = int(sr / fmin)
    tau_min = max(2, int(sr / fmax))
    w = tau_max  # integration window
    frame = w + tau_max
    n_frames = max(0, (len(x) - frame) // hop + 1)
    f0 = np.zeros(n_frames, dtype=np.float32)
    aper = np.ones(n_frames, dtype=np.float32)
    nfft = 1 << int(np.ceil(np.log2(frame + w)))
    batch = 2048
    for start in range(0, n_frames, batch):
        idx = np.arange(start, min(n_frames, start + batch))
        frames = np.stack([x[i * hop : i * hop + frame] for i in idx]).astype(np.float64)
        head = frames[:, :w]
        # r(tau) = sum_j x_j x_{j+tau}, j < w
        corr = np.fft.irfft(np.conj(np.fft.rfft(head, nfft)) * np.fft.rfft(frames, nfft), nfft)[:, : tau_max + 1]
        sq = np.cumsum(frames**2, axis=1)
        sq = np.concatenate([np.zeros((len(idx), 1)), sq], axis=1)
        e0 = sq[:, w][:, None]
        taus = np.arange(tau_max + 1)
        e_tau = sq[:, taus + w] - sq[:, taus]
        d = e0 + e_tau - 2.0 * corr
        d[:, 0] = 0.0
        cum = np.cumsum(d[:, 1:], axis=1) / np.arange(1, tau_max + 1)
        cmnd = np.ones_like(d)
        cmnd[:, 1:] = d[:, 1:] / np.maximum(cum, 1e-12)
        for k, row in enumerate(cmnd):
            below = np.nonzero(row[tau_min:] < threshold)[0]
            if len(below):
                t = tau_min + below[0]
                while t + 1 <= tau_max and row[t + 1] < row[t]:
                    t += 1
            else:
                t = tau_min + int(np.argmin(row[tau_min:]))
                if row[t] > 0.35:
                    continue
            if 1 <= t < tau_max:
                a, b, c = row[t - 1], row[t], row[t + 1]
                denom = a - 2 * b + c
                shift = 0.5 * (a - c) / denom if abs(denom) > 1e-12 else 0.0
            else:
                shift = 0.0
            f0[idx[k]] = sr / (t + shift)
            aper[idx[k]] = row[t]
    return f0, aper


def _onsets(x: np.ndarray, sr: float, hop: int) -> tuple[np.ndarray, np.ndarray]:
    """Spectral-flux onset detection: (onset frame indices, flux envelope)."""
    n_fft = 1024
    n = max(0, (len(x) - n_fft) // hop + 1)
    if n < 3:
        return np.zeros(0, dtype=int), np.zeros(0)
    win = np.hanning(n_fft)
    flux = np.zeros(n)
    prev = None
    for start in range(0, n, 4096):
        idx = np.arange(start, min(n, start + 4096))
        frames = np.stack([x[i * hop : i * hop + n_fft] for i in idx]) * win
        mag = np.log1p(100.0 * np.abs(np.fft.rfft(frames, axis=1)))
        if prev is not None:
            mag_prev = np.vstack([prev[None, :], mag[:-1]])
        else:
            mag_prev = np.vstack([mag[:1], mag[:-1]])
        flux[idx] = np.maximum(mag - mag_prev, 0.0).sum(axis=1)
        prev = mag[-1]
    # Adaptive threshold: local median + a fraction of the global spread.
    k = max(3, int(0.1 * sr / hop))
    pad = np.pad(flux, k, mode="edge")
    local = np.array([np.median(pad[i : i + 2 * k + 1]) for i in range(n)])
    thresh = local + 0.5 * np.std(flux) + 1e-9
    min_gap = int(0.06 * sr / hop)
    peaks: list[int] = []
    for i in range(1, n - 1):
        if flux[i] > thresh[i] and flux[i] >= flux[i - 1] and flux[i] >= flux[i + 1]:
            if peaks and i - peaks[-1] < min_gap:
                if flux[i] > flux[peaks[-1]]:
                    peaks[-1] = i
                continue
            peaks.append(i)
    return np.array(peaks, dtype=int), flux


def _tempo(flux: np.ndarray, frame_rate: float) -> tuple[float | None, float]:
    """(bpm, confidence 0..1) from the onset envelope's autocorrelation."""
    if len(flux) < frame_rate * 4:
        return None, 0.0
    env = flux - flux.mean()
    ac = np.fft.irfft(np.abs(np.fft.rfft(env, 2 * len(env))) ** 2)[: len(env)]
    if ac[0] <= 0:
        return None, 0.0
    ac /= ac[0]
    lags = np.arange(len(ac))
    lo, hi = int(frame_rate * 60 / 220), int(frame_rate * 60 / 50)
    lags_r = lags[lo:hi]
    bpm = 60.0 * frame_rate / np.maximum(lags_r, 1)
    weight = np.exp(-0.5 * (np.log2(bpm / 110.0) / 0.9) ** 2)
    score = ac[lo:hi] * weight
    if not len(score):
        return None, 0.0
    best = int(np.argmax(score))
    lag = lags_r[best]
    if 1 <= best < len(score) - 1:
        a, b, c = ac[lo + best - 1], ac[lo + best], ac[lo + best + 1]
        denom = a - 2 * b + c
        lag = lag + (0.5 * (a - c) / denom if abs(denom) > 1e-12 else 0.0)
    return float(60.0 * frame_rate / lag), float(max(0.0, min(1.0, ac[lo + best])))


# Krumhansl-Kessler key profiles.
_MAJOR = np.array([6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88])
_MINOR = np.array([6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17])


def _key(pc_hist: np.ndarray) -> tuple[str | None, float]:
    if pc_hist.sum() <= 0:
        return None, 0.0
    best, name = -2.0, None
    for root in range(12):
        for profile, mode in ((_MAJOR, "major"), (_MINOR, "minor")):
            r = float(np.corrcoef(pc_hist, np.roll(profile, root))[0, 1])
            if r > best:
                best, name = r, f"{NOTE_NAMES[root]} {mode}"
    return name, best


# ---------------------------------------------------------------------------
# Analysis
# ---------------------------------------------------------------------------


@dataclass
class Take:
    wet: np.ndarray  # [n, ch]
    sr: float
    dry: np.ndarray | None  # [n] or None
    meta: dict


def load_take(wav: str | Path, di_wav: str | Path | None = None) -> Take:
    wet, sr = read_wav(wav)
    dry = None
    if di_wav and Path(di_wav).exists():
        d, dsr = read_wav(di_wav)
        if abs(dsr - sr) < 1e-6:
            dry = d[:, 0]
    meta: dict = {}
    sidecar = Path(wav).with_suffix(".json")
    if sidecar.exists():
        try:
            meta = json.loads(sidecar.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            meta = {}
    return Take(wet=wet, sr=sr, dry=dry, meta=meta)


def analyze(take: Take, max_notes: int = 40) -> dict:
    sr = take.sr
    wet_mono = take.wet.mean(axis=1)
    src = take.dry if take.dry is not None else wet_mono
    duration = len(wet_mono) / sr
    hints: list[str] = []
    caveats: list[str] = []
    if take.dry is None:
        caveats.append("No DI file: pitch and timing were read from the processed signal (less precise with distortion).")

    # --- Levels -----------------------------------------------------------
    wet_peak = float(np.max(np.abs(take.wet))) if take.wet.size else 0.0
    clipped = int(np.count_nonzero(np.abs(take.wet) >= 0.999))
    levels: dict[str, Any] = {"output_peak_db": round(float(_db(wet_peak)), 1), "output_clipped_samples": clipped}
    if take.dry is not None:
        di_peak = float(np.max(np.abs(take.dry)))
        levels["input_peak_db"] = round(float(_db(di_peak)), 1)
        if di_peak >= 0.98:
            hints.append("The input hits 0 dBFS: lower the gain on your audio interface a little, it is clipping before the plugin.")
        elif di_peak < 10 ** (-24 / 20):
            hints.append(f"The input peaks at only {levels['input_peak_db']} dBFS: raise the interface gain (aim for peaks around -12 to -6 dBFS) for a better signal-to-noise ratio and a more realistic amp response.")
    if clipped > sr * 0.001:
        hints.append("The output clips: lower the output level (or the last block's output gain).")

    # --- Activity (10 ms frames) -------------------------------------------
    hop10 = max(1, int(sr * 0.01))
    rms_src = _db(_frame_rms(src, hop10))
    rms_wet = _db(_frame_rms(wet_mono, hop10))
    floor = float(np.percentile(rms_src, 10)) if len(rms_src) else -120.0
    active_thr = max(floor + 15.0, -55.0)
    active = rms_src > active_thr
    played = float(active.mean()) if len(active) else 0.0
    quiet_wet = rms_wet[~active] if len(rms_wet) == len(active) else np.zeros(0)
    noise_db = float(np.median(quiet_wet)) if len(quiet_wet) > 50 else None
    activity = {"played_percent": round(100 * played, 1)}
    if noise_db is not None:
        activity["noise_between_notes_db"] = round(noise_db, 1)
        if noise_db > -55:
            hints.append(f"Between phrases the output sits at {noise_db:.0f} dBFS of noise/hum: turn on or raise the noise gate, or mute the strings with the picking hand when you stop.")
    if played < 0.02:
        return {"duration_s": round(duration, 2), "levels": levels, "activity": activity,
                "hints": ["Almost nothing was played in this take."], "caveats": caveats}

    # --- Onsets, tempo, timing --------------------------------------------
    target = 16000.0
    x16 = _resample(src, sr, target)
    hop = 160  # 10 ms at 16 kHz
    frame_rate = target / hop
    onset_idx, flux = _onsets(x16, target, hop)
    onset_t = onset_idx / frame_rate
    bpm, bpm_conf = _tempo(flux, frame_rate)
    timing: dict[str, Any] = {"onsets": int(len(onset_t))}
    if len(onset_t) and played > 0:
        timing["notes_per_second_while_playing"] = round(len(onset_t) / max(played * duration, 1e-6), 2)
    if bpm and len(onset_t) >= 8:
        timing["estimated_bpm"] = round(bpm, 1)
        timing["tempo_confidence"] = round(bpm_conf, 2)
        # Distance of each onset to the nearest 16th-note grid line, grid
        # phase fitted by circular mean.
        grid = 60.0 / bpm / 4.0
        phases = 2 * np.pi * (onset_t % grid) / grid
        phase0 = float(np.angle(np.mean(np.exp(1j * phases))))
        offset = phase0 / (2 * np.pi) * grid
        dev = ((onset_t - offset + grid / 2) % grid) - grid / 2
        dev_ms = np.abs(dev) * 1000.0
        timing["median_deviation_ms"] = round(float(np.median(dev_ms)), 1)
        timing["within_20ms_percent"] = round(100.0 * float(np.mean(dev_ms <= 20.0)), 1)
        # Drift: tempo from inter-onset intervals in the first vs last third.
        ioi = np.diff(onset_t)
        ioi = ioi[(ioi > grid * 0.6) & (ioi < 60.0 / bpm * 2.2)]
        if len(ioi) >= 9:
            third = len(ioi) // 3
            early, late = np.median(ioi[:third]), np.median(ioi[-third:])
            timing["tempo_drift_percent"] = round(100.0 * (early / late - 1.0), 1)
            if abs(timing["tempo_drift_percent"]) > 4:
                trend = "speed up" if timing["tempo_drift_percent"] > 0 else "slow down"
                hints.append(f"You tend to {trend} over the take ({timing['tempo_drift_percent']:+.0f}% from start to end): practise with a metronome at {round(bpm)} bpm.")
        if bpm_conf >= 0.3:
            if timing["median_deviation_ms"] > 25:
                hints.append(f"Timing is loose against the beat (notes land a median {timing['median_deviation_ms']:.0f} ms off the 16th-note grid at {round(bpm)} bpm): slow down 10-20 bpm with a click and lock in.")
            elif timing["median_deviation_ms"] < 12:
                hints.append("Timing is tight against the beat.")
        else:
            caveats.append("No steady pulse detected (free time, rubato or sparse playing): timing numbers are only indicative.")

    # --- Pitch, notes, key, tuning -----------------------------------------
    f0, aper = _yin(x16, target, hop)
    act16 = np.repeat(active, max(1, int(round(hop10 / (sr * 0.01) )))) if False else None  # noqa: F841 (kept simple below)
    # Map 10 ms activity frames to the 16 kHz pitch frames (both 10 ms).
    m = min(len(f0), len(active))
    voiced = (f0[:m] > 0) & (aper[:m] < 0.2) & active[:m]
    voiced_ratio = float(voiced.sum() / max(1, active[:m].sum()))
    midi = np.where(voiced, 69 + 12 * np.log2(np.maximum(f0[:m], 1e-6) / 440.0), np.nan)

    notes: list[dict] = []
    i = 0
    while i < m:
        if not voiced[i]:
            i += 1
            continue
        j = i + 1
        while j < m and voiced[j] and abs(midi[j] - np.nanmedian(midi[i:j])) < 0.6:
            j += 1
        if j - i >= 6:  # >= 60 ms
            seg = midi[i:j]
            core = seg[len(seg) // 4 : max(len(seg) // 4 + 1, 3 * len(seg) // 4)]
            center = float(np.median(core))
            notes.append({
                "t": round(i / frame_rate, 2),
                "dur": round((j - i) / frame_rate, 2),
                "midi": center,
                "cents": float((center - round(center)) * 100.0),
                "wobble": float(np.std(core) * 100.0),
            })
        i = j

    pitch: dict[str, Any] = {"monophonic_percent": round(100 * voiced_ratio, 1), "notes_detected": len(notes)}
    if voiced_ratio < 0.35:
        caveats.append("Mostly chords or noisy playing: single-note pitch analysis covers only part of the take.")
    if notes:
        mids = np.array([n["midi"] for n in notes])
        durs = np.array([n["dur"] for n in notes])
        cents = np.array([n["cents"] for n in notes])
        offset = float(np.median(cents))
        pitch["tuning_offset_cents"] = round(offset, 1)
        in_tune = cents - offset
        pitch["intonation_mean_abs_cents"] = round(float(np.mean(np.abs(in_tune))), 1)
        pitch["notes_off_by_15c_percent"] = round(100.0 * float(np.mean(np.abs(in_tune) > 15)), 1)
        pitch["range"] = f"{_midi_name(mids.min())} - {_midi_name(mids.max())}"
        pc = np.zeros(12)
        for mm, dd in zip(mids, durs):
            pc[int(round(mm)) % 12] += dd
        key, key_r = _key(pc)
        if key:
            pitch["key_guess"] = key
            pitch["key_confidence"] = round(key_r, 2)
        order = np.argsort(-pc)
        pitch["most_played"] = [NOTE_NAMES[k] for k in order[:5] if pc[k] > 0]
        if abs(offset) > 10 and len(notes) >= 8:
            hints.append(f"The guitar sounds about {abs(offset):.0f} cents {'sharp' if offset > 0 else 'flat'} overall: retune (A = 440 Hz) before the next take.")
        if pitch["intonation_mean_abs_cents"] > 12 and len(notes) >= 8:
            hints.append(f"Intonation wanders (notes average {pitch['intonation_mean_abs_cents']:.0f} cents off): check bends reach pitch and that you're not pressing too hard on the frets.")
        wob = np.array([n["wobble"] for n in notes if n["dur"] >= 0.25])
        if len(wob) >= 5:
            pitch["sustained_note_wobble_cents"] = round(float(np.median(wob)), 1)
    pitch["notes"] = [
        {"t": n["t"], "note": _midi_name(n["midi"]), "cents": round(n["cents"], 0), "dur": n["dur"]}
        for n in notes[:max_notes]
    ]

    # --- Dynamics ----------------------------------------------------------
    dynamics: dict[str, Any] = {}
    act_wet = rms_wet[: len(active)][active[: len(rms_wet)]]
    if len(act_wet) > 20:
        dynamics["output_range_db"] = round(float(np.percentile(act_wet, 95) - np.percentile(act_wet, 10)), 1)
    if len(onset_idx) >= 6:
        src_frames = _db(_frame_rms(x16, hop))
        peaks = np.array([src_frames[k : k + 5].max() for k in onset_idx if k + 1 < len(src_frames)])
        if len(peaks) >= 6:
            spread = float(np.std(peaks))
            dynamics["pick_attack_spread_db"] = round(spread, 1)
            if spread > 6:
                hints.append(f"Picking strength is uneven (attacks vary by ±{spread:.0f} dB): work on a consistent pick attack, or add a light compressor before the amp.")

    # --- Tone (spectral balance of the processed sound) ----------------------
    tone: dict[str, Any] = {}
    seg = wet_mono[: (len(wet_mono) // hop10) * hop10].reshape(-1, hop10)[: len(active)][active[: len(wet_mono) // hop10]].ravel()
    if len(seg) > 4096:
        n_fft = 4096
        k = len(seg) // n_fft
        frames = seg[: k * n_fft].reshape(k, n_fft) * np.hanning(n_fft)
        psd = np.mean(np.abs(np.fft.rfft(frames, axis=1)) ** 2, axis=0)
        f = np.fft.rfftfreq(n_fft, 1.0 / sr)
        total = psd[(f >= 40)].sum() + 1e-20
        bands = {"low_<250Hz": (40, 250), "low_mid_250-800": (250, 800), "mid_800-2.5k": (800, 2500),
                 "presence_2.5-5k": (2500, 5000), "high_5-10k": (5000, 10000), "air_>10k": (10000, sr / 2)}
        share = {name: round(100.0 * psd[(f >= lo) & (f < hi)].sum() / total, 1) for name, (lo, hi) in bands.items()}
        tone["energy_percent"] = share
        tone["spectral_centroid_hz"] = round(float((psd * f)[f >= 40].sum() / total))
        fizz = share["high_5-10k"] + share["air_>10k"]
        if fizz > 6:
            hints.append(f"The tone has a lot of fizz above 5 kHz ({fizz:.0f}% of the energy): try a high cut around 6-7 kHz, a darker cab IR, or less gain.")
        if share["low_<250Hz"] > 45:
            hints.append("The low end dominates (boomy): try a low cut around 80-100 Hz or a little less bass.")
        if share["low_mid_250-800"] > 50:
            hints.append("Lots of low-mid (250-800 Hz) energy, it can sound muddy: a gentle cut around 400 Hz may clean it up.")

    # --- Wrap up -----------------------------------------------------------
    out: dict[str, Any] = {
        "duration_s": round(duration, 2),
        "sample_rate": int(sr),
        "levels": levels,
        "activity": activity,
        "timing": timing,
        "pitch": pitch,
        "dynamics": dynamics,
        "tone": tone,
        "hints": hints,
        "caveats": caveats,
    }
    rig = take.meta.get("rig")
    if rig:
        out["rig"] = {k: v for k, v in rig.items() if k != "faceplate"}
    return out
