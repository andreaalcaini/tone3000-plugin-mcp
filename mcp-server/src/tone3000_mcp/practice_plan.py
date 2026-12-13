"""Daily practice routines: the exercise library, the sound for each
exercise, and the pure planning logic (no network, no plugin).

A routine is a short list of steps (warm-up, technique, rhythm, lead/chords,
free playing), each with its minutes, a metronome tempo and the sound to
load. Exercises rotate day by day, and the tempo of each exercise follows the
player's own progress (see ``next_bpm``).

Texts are in Italian: they are read out to the player as they are.
"""

from __future__ import annotations

import datetime as dt
from dataclasses import dataclass, field
from typing import Any

LEVELS = ("principiante", "intermedio", "avanzato")
CATEGORIES = ("warmup", "technique", "rhythm", "lead", "improv")
CATEGORY_LABELS = {
    "warmup": "Riscaldamento",
    "technique": "Tecnica",
    "rhythm": "Ritmica",
    "lead": "Solista e accordi",
    "improv": "Suonare libero",
}
# Share of the session per category; 15 minutes -> 2/4/4/3/2.
CATEGORY_WEIGHTS = {"warmup": 2, "technique": 4, "rhythm": 4, "lead": 3, "improv": 2}

MIN_MINUTES, MAX_MINUTES = 5, 60
MIN_BPM, MAX_BPM = 40, 220
FEELS = ("easy", "ok", "hard")
# Tempo change for the next session, by how the last one felt.
FEEL_STEP = {"easy": 6, "ok": 3, "hard": -4}


@dataclass(frozen=True)
class Sound:
    key: str
    label: str
    query: str
    gear: str
    model_hints: tuple[str, ...]
    pickup: str
    gate_threshold_db: float | None  # None = gate off


# Pickup notes are for a Strat HSS (5-way: 1 bridge humbucker ... 5 neck).
SOUNDS: dict[str, Sound] = {
    "clean": Sound(
        "clean", "Pulito", "Fender Twin Reverb clean", "amp-cab", ("clean",),
        "collo (posizione 5) o collo+centrale (posizione 4)", None,
    ),
    "edge": Sound(
        "edge", "Al limite della saturazione", "Fender Deluxe Reverb edge of breakup", "amp-cab",
        ("edge", "breakup", "break", "crunch", "drive"),
        "centrale (posizione 3) o posizione 4; volume della chitarra a 7-8 per pulire", None,
    ),
    "crunch": Sound(
        "crunch", "Crunch rock", "Marshall Plexi crunch", "amp-cab", ("crunch", "drive", "rhythm"),
        "ponte (humbucker, posizione 1)", -65.0,
    ),
    "lead": Sound(
        "lead", "Lead saturo", "high gain lead", "amp-cab", ("lead", "boost", "high gain", "solo"),
        "ponte (humbucker, posizione 1)", -55.0,
    ),
}


@dataclass(frozen=True)
class Exercise:
    id: str
    category: str
    title: str
    sound: str
    bpm: tuple[int, int, int]  # starting tempo by level
    subdivision: str
    instructions: str
    goal: str


EXERCISES: tuple[Exercise, ...] = (
    # -- warm-up ---------------------------------------------------------
    Exercise(
        "warmup-chromatic", "warmup", "Cromatico 1-2-3-4", "clean", (60, 80, 100), "crome",
        "Dita 1-2-3-4 sui tasti 1-4, una nota per dito, dalla sesta alla prima corda e ritorno; "
        "a ogni giro sali di un tasto. Pennata alternata, dita vicine alla tastiera.",
        "Note pari e pulite, nessuna corda che suona quando non deve.",
    ),
    Exercise(
        "warmup-spider", "warmup", "Spider walk", "clean", (50, 70, 90), "crome",
        "Permutazione 1-3-2-4 su due corde vicine alla volta (dito 1 e 3 sulla corda bassa, 2 e 4 "
        "sulla successiva), scendendo verso la prima corda. Il dito che finisce resta giù finché non serve.",
        "Indipendenza delle dita senza tensione nel polso.",
    ),
    Exercise(
        "warmup-slurs", "warmup", "Legature morbide", "clean", (60, 72, 90), "crome",
        "Su ogni corda: pennata sul 5° tasto, hammer-on al 7°, pull-off di nuovo al 5°. Poi 5-8. "
        "Rilassa la mano tra una corda e l'altra.",
        "Hammer-on e pull-off allo stesso volume della nota pennata.",
    ),
    # -- technique -------------------------------------------------------
    Exercise(
        "technique-alternate", "technique", "Pennata alternata, 3 note per corda", "crunch",
        (70, 90, 110), "terzine di crome",
        "Scala di La minore, tre note per corda, in pennata alternata stretta (giù-su-giù, su-giù-su). "
        "Palm mute leggero sulle corde basse. Su e giù per tutta la scala.",
        "Ogni nota a tempo con il metronomo; aumenta solo quando è pulito per due giri di fila.",
    ),
    Exercise(
        "technique-string-skip", "technique", "Salto di corda", "clean", (60, 75, 95), "crome",
        "Accordo di La minore in prima posizione: alterna basso (corda 5) e note acute (corde 3, 2, 1) "
        "saltando le corde in mezzo. Poi Do, Sol, Mi minore.",
        "Precisione della mano destra: niente corde sbagliate toccate.",
    ),
    Exercise(
        "technique-legato", "technique", "Legato a tre note", "lead", (60, 80, 100), "terzine di crome",
        "Pentatonica e scala di La minore: pennata solo sulla prima nota di ogni corda, il resto con "
        "hammer-on salendo e pull-off scendendo. Silenzia le corde con il palmo destro.",
        "Volume uniforme tra note pennate e legate, niente rumore dalle corde libere.",
    ),
    Exercise(
        "technique-bends", "technique", "Bending intonati", "edge", (60, 66, 72), "semiminime",
        "Suona la nota di arrivo (es. 10° tasto corda 2), poi raggiungila con un bending di un tono dal "
        "7° tasto corda 3. Alterna mezzo tono, un tono, un tono e mezzo. Usa tre dita per spingere.",
        "Bending che arrivano esattamente sulla nota, controllati a orecchio o con l'accordatore.",
    ),
    Exercise(
        "technique-vibrato", "technique", "Vibrato a tempo", "lead", (60, 70, 80), "crome (2 oscillazioni per battito)",
        "Note lunghe su corde 2 e 3: vibrato con il polso, una oscillazione per ogni crome del metronomo. "
        "Poi prova sui bending (vibrato sulla nota tirata).",
        "Vibrato regolare, sempre alla stessa ampiezza.",
    ),
    # -- rhythm ----------------------------------------------------------
    Exercise(
        "rhythm-palm-mute", "rhythm", "Palm mute in crome e terzine", "crunch", (80, 100, 120), "crome, poi terzine",
        "Power chord E5, G5, A5, C5: 4 battute in crome con palm mute, 4 battute in terzine, poi accenti "
        "aperti (senza palm mute) sul primo tempo di ogni battuta.",
        "Mano destra costante, differenza netta tra note smorzate e aperte.",
    ),
    Exercise(
        "rhythm-funk", "rhythm", "Funk a sedicesimi", "clean", (80, 90, 100), "semicrome",
        "Accordo di Mi9 (o E7) sul 7° tasto: la mano destra va sempre su e giù a sedicesimi, la sinistra "
        "smorza le corde e preme solo sugli accenti (tempo 2 e 4, poi sull'ultimo sedicesimo).",
        "Il braccio non si ferma mai; il groove lo fanno gli accenti, non il volume.",
    ),
    Exercise(
        "rhythm-shuffle", "rhythm", "Shuffle blues in La", "edge", (70, 85, 100), "terzine (swing)",
        "Giro blues di 12 battute in La con il classico pattern basso (5-7 sulla corda 5, poi 4 e 5 per "
        "Re e Mi). Sentimento swing: la seconda nota della coppia arriva in ritardo.",
        "Swing costante per tutti e 12 i giri, cambi di accordo senza esitare.",
    ),
    Exercise(
        "rhythm-strumming", "rhythm", "Strumming e cambi accordo", "clean", (70, 85, 100), "crome",
        "Sol - Do - Re - Mi minore, 2 battute ciascuno, pattern giù, giù-su, su-giù-su. "
        "Cambia accordo sull'ultima crome della battuta, senza fermare la mano.",
        "Cambi puliti a tempo; se un cambio va lento, ripeti solo quella coppia di accordi.",
    ),
    Exercise(
        "rhythm-riff", "rhythm", "Riff rock con accenti", "crunch", (90, 105, 120), "crome",
        "Riff su corda 6 libera alternata a power chord (G5, A5, D5): Mi basso in palm mute, power chord "
        "aperti e accentati. Inventa la tua combinazione di 2 battute e ripetila.",
        "Il riff deve suonare uguale per 8 ripetizioni di fila.",
    ),
    # -- lead / chords ---------------------------------------------------
    Exercise(
        "lead-pentatonic", "lead", "Pentatonica nelle 5 posizioni", "lead", (60, 80, 100), "crome",
        "Pentatonica minore di La: posizione 1 (5° tasto), poi 2, 3, 4, 5 su per il manico. "
        "Ogni posizione su e giù, poi collega due posizioni scivolando su una corda.",
        "Conoscere dove sono le toniche (La) in ogni posizione.",
    ),
    Exercise(
        "lead-sequences", "lead", "Sequenze di quattro note", "lead", (60, 75, 95), "semicrome",
        "Pentatonica di La, posizione 1, in gruppi di quattro: 1-2-3-4, 2-3-4-5, 3-4-5-6... "
        "salendo e scendendo. Pennata alternata.",
        "Fluidità: la sequenza non deve sembrare un esercizio ma una frase.",
    ),
    Exercise(
        "lead-triads", "lead", "Triadi sulle corde acute", "clean", (60, 70, 85), "semiminime",
        "Triadi maggiori di Do, Fa, Sol sulle corde 1-2-3 in tutti e tre i rivolti, salendo per il manico. "
        "Poi le stesse in minore.",
        "Trovare ogni accordo in tre punti del manico senza guardare.",
    ),
    Exercise(
        "lead-arpeggios", "lead", "Arpeggi di settima", "edge", (60, 72, 90), "crome",
        "Arpeggi di Am7, Dm7, G7, Cmaj7 in una posizione (5°-8° tasto), una nota per corda dove possibile. "
        "Suona l'arpeggio, poi l'accordo pieno.",
        "Sentire il colore di ogni accordo mentre lo arpeggi.",
    ),
    # -- free playing ----------------------------------------------------
    Exercise(
        "improv-one-string", "improv", "Improvvisazione su una corda", "edge", (70, 80, 90), "libera",
        "Improvvisa usando solo la corda 2 (Si) su un bordone di La: scivolate, bending, vibrato. "
        "Pensa in frasi corte con pause.",
        "Melodia e espressione con pochissime note.",
    ),
    Exercise(
        "improv-call-response", "improv", "Domanda e risposta", "edge", (70, 80, 90), "libera",
        "Suona una frase di 2 battute (domanda), poi rispondi con 2 battute simili ma che \"chiudono\" sulla "
        "tonica. Pentatonica di La, lascia respirare le pause.",
        "Frasi che si parlano tra loro invece di note a caso.",
    ),
    Exercise(
        "improv-dynamics", "improv", "Dinamica con il volume della chitarra", "crunch", (70, 80, 90), "libera",
        "Improvvisa liberamente passando dal volume della chitarra a 4 (quasi pulito) a 10 (saturo) e "
        "ritorno, e dalla pennata leggera a quella forte. Il suono cambia con te.",
        "Controllare il carattere del suono con le mani, senza toccare l'ampli.",
    ),
)

EXERCISES_BY_ID = {e.id: e for e in EXERCISES}


# ---------------------------------------------------------------------------
# Planning
# ---------------------------------------------------------------------------


def split_minutes(total: int, focus: str | None = None) -> dict[str, int]:
    """Minutes per category, summing to `total`; `focus` doubles one category's share."""
    total = max(MIN_MINUTES, min(MAX_MINUTES, int(total)))
    weights = dict(CATEGORY_WEIGHTS)
    if focus in weights:
        weights[focus] *= 2
    wsum = sum(weights.values())
    raw = {c: total * w / wsum for c, w in weights.items()}
    out = {c: max(1, int(v)) for c, v in raw.items()}
    # Hand out (or take back) the rounding remainder by largest fraction.
    by_fraction = sorted(CATEGORIES, key=lambda c: raw[c] - int(raw[c]), reverse=True)
    i = 0
    while sum(out.values()) < total:
        out[by_fraction[i % len(by_fraction)]] += 1
        i += 1
    while sum(out.values()) > total:
        c = max(out, key=lambda k: out[k])
        out[c] -= 1
    return out


def pick_exercise(category: str, day: dt.date, exclude: set[str] | None = None) -> Exercise:
    """Rotate through a category day by day, so consecutive days differ."""
    pool = [e for e in EXERCISES if e.category == category and e.id not in (exclude or set())]
    if not pool:
        pool = [e for e in EXERCISES if e.category == category]
    offset = CATEGORIES.index(category) * 2
    return pool[(day.toordinal() + offset) % len(pool)]


def next_bpm(ex: Exercise, level: str, progress: dict[str, Any] | None) -> int:
    """Today's tempo: the last tempo reached, nudged by how it felt; else the level's start."""
    base = ex.bpm[LEVELS.index(level) if level in LEVELS else 1]
    if not progress or not progress.get("bpm"):
        return base
    bpm = int(progress["bpm"]) + FEEL_STEP.get(progress.get("feel", "ok"), 0)
    return max(MIN_BPM, min(MAX_BPM, bpm))


def sound_view(key: str, resolved: dict[str, Any] | None) -> dict[str, Any]:
    s = SOUNDS[key]
    view: dict[str, Any] = {
        "key": s.key,
        "label": s.label,
        "pickup": s.pickup,
        "noise_gate": "spento" if s.gate_threshold_db is None else f"acceso, {s.gate_threshold_db:g} dB",
    }
    if resolved:
        view.update({k: resolved.get(k) for k in ("tone_id", "tone_title", "model_id", "model_name")})
    return view


@dataclass
class PlanInput:
    day: dt.date
    minutes: int = 15
    level: str = "intermedio"
    focus: str | None = None
    progress: dict[str, dict[str, Any]] = field(default_factory=dict)
    sounds: dict[str, dict[str, Any]] = field(default_factory=dict)
    exclude: set[str] = field(default_factory=set)


def build_routine(p: PlanInput) -> dict[str, Any]:
    minutes = split_minutes(p.minutes, p.focus)
    steps = []
    for n, cat in enumerate(CATEGORIES, start=1):
        ex = pick_exercise(cat, p.day, p.exclude)
        steps.append({
            "step": n,
            "exercise_id": ex.id,
            "section": CATEGORY_LABELS[cat],
            "title": ex.title,
            "minutes": minutes[cat],
            "bpm": next_bpm(ex, p.level, p.progress.get(ex.id)),
            "subdivision": ex.subdivision,
            "instructions": ex.instructions,
            "goal": ex.goal,
            "sound": sound_view(ex.sound, p.sounds.get(ex.sound)),
            "done": False,
        })
    return {
        "date": p.day.isoformat(),
        "level": p.level,
        "focus": p.focus,
        "total_minutes": sum(minutes.values()),
        "steps": steps,
    }


def model_by_hints(models: list[dict], hints: tuple[str, ...]) -> dict | None:
    """The first model whose name contains a hint (hints in priority order), else the first model."""
    if not models:
        return None
    for h in hints:
        for m in models:
            if h in str(m.get("name", "")).lower():
                return m
    return models[0]
