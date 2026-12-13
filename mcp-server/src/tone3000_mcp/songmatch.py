"""Pure helpers for matching a song's guitar tone: the player's guitar and
pickups, the EQ/gain that makes one pickup type sound closer to another,
gear-name aliases for catalog searches, and the scoring that picks the best
catalog tone and model variant for each piece of the reference rig.

Nothing here talks to the network; server.py wires it to the catalog and
the plugin bridge.
"""

from __future__ import annotations

import math
import re
from dataclasses import dataclass, field
from typing import Literal

PickupType = Literal["single", "humbucker", "p90"]
Position = Literal["neck", "middle", "bridge"]

# ---------------------------------------------------------------------------
# Guitars
# ---------------------------------------------------------------------------


@dataclass
class Guitar:
    """Which pickup type sits in each position. `label` is what the player said."""

    label: str
    pickups: dict[str, str] = field(default_factory=dict)

    def has(self, ptype: str) -> list[str]:
        return [pos for pos, t in self.pickups.items() if t == ptype]


_LAYOUT = re.compile(r"\b([HSP]{2,3})\b")
_LETTER = {"H": "humbucker", "S": "single", "P": "p90"}


def parse_guitar(text: str | None) -> Guitar | None:
    """'Strat HSS', 'SSS', 'Les Paul', 'Tele', 'HH', 'SG P90'... -> pickups by
    position. Layout letters read bridge first (HSS = humbucker at the bridge),
    as guitar makers write them. None when nothing is recognised."""
    if not text or not text.strip():
        return None
    t = text.strip()
    low = t.lower()
    m = _LAYOUT.search(t.upper())
    if m:
        letters = m.group(1)
        positions = ["bridge", "middle", "neck"] if len(letters) == 3 else ["bridge", "neck"]
        return Guitar(t, {pos: _LETTER[c] for pos, c in zip(positions, letters)})
    if "p90" in low or "p-90" in low:
        return Guitar(t, {"bridge": "p90", "neck": "p90"})
    if any(k in low for k in ("les paul", "lp ", "sg", "335", "es-3", "humbucker", "explorer", "flying v")) or low == "lp":
        return Guitar(t, {"bridge": "humbucker", "neck": "humbucker"})
    if any(k in low for k in ("tele", "telecaster")):
        return Guitar(t, {"bridge": "single", "neck": "single"})
    if any(k in low for k in ("strat", "stratocaster", "single coil", "single-coil")):
        return Guitar(t, {"bridge": "single", "middle": "single", "neck": "single"})
    return None


def normalize_pickup(text: str | None) -> tuple[str | None, str | None]:
    """'neck single coil', 'bridge humbucker', 'P90', 'middle'... ->
    (position, type); either may be None."""
    if not text:
        return None, None
    low = text.lower()
    pos = next((p for p in ("neck", "middle", "bridge") if p in low), None)
    if "humbuck" in low or re.search(r"\bhb\b", low):
        ptype = "humbucker"
    elif "p90" in low or "p-90" in low:
        ptype = "p90"
    elif "single" in low:
        ptype = "single"
    else:
        ptype = None
    return pos, ptype


# Pre-EQ and input trim that push one pickup type toward another. These are
# starting points by ear, not measurements: humbuckers are louder, fatter in
# the low mids and darker on top than Strat-style single coils; P90s sit in
# between with a mid bump. Applied as the first block's pre-EQ (what the amp
# "hears"), on the bands the plugin's block EQ reserves for these shapes:
# 1 low shelf, 2 bell, 4 high shelf.
_COMP: dict[tuple[str, str], dict] = {
    # (player's pickup, reference pickup)
    ("humbucker", "single"): {
        "input_gain_db": -3.0,
        "bands": [
            {"index": 1, "type": "lowshelf", "freqHz": 180.0, "gainDb": -2.0, "q": 0.7},
            {"index": 2, "type": "bell", "freqHz": 400.0, "gainDb": -2.5, "q": 1.0},
            {"index": 4, "type": "highshelf", "freqHz": 3500.0, "gainDb": 2.5, "q": 0.7},
        ],
    },
    ("single", "humbucker"): {
        "input_gain_db": 3.0,
        "bands": [
            {"index": 1, "type": "lowshelf", "freqHz": 180.0, "gainDb": 1.5, "q": 0.7},
            {"index": 2, "type": "bell", "freqHz": 500.0, "gainDb": 2.0, "q": 0.8},
            {"index": 4, "type": "highshelf", "freqHz": 4000.0, "gainDb": -2.5, "q": 0.7},
        ],
    },
    ("single", "p90"): {
        "input_gain_db": 1.5,
        "bands": [
            {"index": 2, "type": "bell", "freqHz": 700.0, "gainDb": 1.5, "q": 0.9},
            {"index": 4, "type": "highshelf", "freqHz": 4500.0, "gainDb": -1.0, "q": 0.7},
        ],
    },
    ("humbucker", "p90"): {
        "input_gain_db": -1.5,
        "bands": [
            {"index": 1, "type": "lowshelf", "freqHz": 180.0, "gainDb": -1.0, "q": 0.7},
            {"index": 4, "type": "highshelf", "freqHz": 3500.0, "gainDb": 1.5, "q": 0.7},
        ],
    },
    ("p90", "single"): {
        "input_gain_db": -1.5,
        "bands": [
            {"index": 2, "type": "bell", "freqHz": 700.0, "gainDb": -1.5, "q": 0.9},
            {"index": 4, "type": "highshelf", "freqHz": 4000.0, "gainDb": 1.0, "q": 0.7},
        ],
    },
    ("p90", "humbucker"): {
        "input_gain_db": 1.5,
        "bands": [
            {"index": 1, "type": "lowshelf", "freqHz": 180.0, "gainDb": 1.0, "q": 0.7},
            {"index": 4, "type": "highshelf", "freqHz": 3500.0, "gainDb": -1.5, "q": 0.7},
        ],
    },
}

_POS_IT = {"neck": "manico", "middle": "centrale", "bridge": "ponte"}


@dataclass
class PickupPlan:
    """Which pickup to play and the compensation to apply for it."""

    position: str | None
    player_type: str | None
    reference_type: str | None
    input_gain_db: float = 0.0
    bands: list[dict] = field(default_factory=list)
    advice: str = ""

    def as_dict(self) -> dict:
        out = {
            "play_pickup": self.position,
            "player_pickup_type": self.player_type,
            "reference_pickup_type": self.reference_type,
            "input_trim_db": self.input_gain_db or None,
            "pre_eq_bands": self.bands or None,
            "advice": self.advice or None,
        }
        return {k: v for k, v in out.items() if v is not None}


def plan_pickup(guitar: Guitar | None, reference_pickup: str | None) -> PickupPlan:
    """Pick the player's pickup closest to the reference one (same type,
    preferring the same position) and, when the types differ, the
    compensation EQ and input trim."""
    ref_pos, ref_type = normalize_pickup(reference_pickup)
    if guitar is None or not guitar.pickups:
        return PickupPlan(ref_pos, None, ref_type, advice="Chitarra del giocatore non indicata: nessuna compensazione.")
    if ref_type is None:
        pos = ref_pos if ref_pos in guitar.pickups else next(iter(guitar.pickups))
        return PickupPlan(pos, guitar.pickups.get(pos), None,
                          advice=f"Pickup di riferimento sconosciuto: usa il {_POS_IT.get(pos, pos)}.")

    same_type = guitar.has(ref_type)
    if same_type:
        pos = ref_pos if ref_pos in same_type else same_type[0]
        if ref_pos and pos != ref_pos:
            note = f" (l'originale è al {_POS_IT.get(ref_pos, ref_pos)})"
        else:
            note = ""
        return PickupPlan(pos, ref_type, ref_type,
                          advice=f"Usa il pickup al {_POS_IT.get(pos, pos)} ({ref_type}){note}: nessuna compensazione.")

    # No pickup of that type: same position if the guitar has it, else the
    # bridge for drive-y reference tones' bite.
    pos = ref_pos if ref_pos in guitar.pickups else ("bridge" if "bridge" in guitar.pickups else next(iter(guitar.pickups)))
    ptype = guitar.pickups[pos]
    comp = _COMP.get((ptype, ref_type), {"input_gain_db": 0.0, "bands": []})
    advice = (
        f"La tua chitarra non ha un {ref_type} come l'originale: usa il {_POS_IT.get(pos, pos)} ({ptype}); "
        f"un EQ in ingresso e {comp['input_gain_db']:+.1f} dB di gain lo avvicinano al {ref_type}."
    )
    if ptype == "humbucker" and ref_type == "single" and "middle" in guitar.pickups:
        advice += " Se hai lo split del humbucker (posizione 4 sullo switch a 5 vie) prova anche quella."
    return PickupPlan(pos, ptype, ref_type, comp["input_gain_db"], [dict(b) for b in comp["bands"]], advice)


# ---------------------------------------------------------------------------
# Catalog search terms
# ---------------------------------------------------------------------------

# Famous gear -> names creators use in TONE3000 titles. Keys are matched as
# lowercase substrings of the gear name Claude gives.
GEAR_ALIASES: dict[str, list[str]] = {
    "big muff": ["Big Muff", "Muff"],
    "tube screamer": ["Tube Screamer", "TS808", "TS9"],
    "ts808": ["TS808", "Tube Screamer"],
    "ts9": ["TS9", "Tube Screamer"],
    "klon": ["Klon", "Centaur"],
    "rat": ["ProCo RAT", "RAT"],
    "fuzz face": ["Fuzz Face", "Fuzz"],
    "tone bender": ["Tone Bender", "Fuzz"],
    "ds-1": ["DS-1", "Boss DS1"],
    "sd-1": ["SD-1", "Super Overdrive"],
    "blues driver": ["Blues Driver", "BD-2"],
    "treble booster": ["Treble Booster", "Rangemaster"],
    "rangemaster": ["Rangemaster", "Treble Booster"],
    "colorsound": ["Colorsound", "Power Boost"],
    "plexi": ["Plexi", "1959", "Super Lead"],
    "1959": ["1959", "Plexi", "Super Lead"],
    "jtm45": ["JTM45", "JTM 45"],
    "jcm800": ["JCM800", "2203", "JCM 800"],
    "jcm900": ["JCM900", "JCM 900"],
    "hiwatt": ["Hiwatt", "DR103", "Custom 100"],
    "ac30": ["AC30", "Vox AC30"],
    "ac15": ["AC15", "Vox AC15"],
    "twin reverb": ["Twin Reverb", "Fender Twin"],
    "deluxe reverb": ["Deluxe Reverb", "Fender Deluxe"],
    "bassman": ["Bassman", "5F6"],
    "princeton": ["Princeton"],
    "dual rectifier": ["Dual Rectifier", "Rectifier", "Recto"],
    "rectifier": ["Rectifier", "Recto"],
    "mark iic": ["Mark IIC", "Mark II", "Boogie"],
    "mark iv": ["Mark IV", "Boogie"],
    "5150": ["5150", "6505"],
    "6505": ["6505", "5150"],
    "slo": ["SLO", "Soldano"],
    "dumble": ["Dumble", "ODS", "Overdrive Special"],
    "jc-120": ["JC-120", "Jazz Chorus"],
    "orange": ["Orange", "Rockerverb", "OR120"],
    "matchless": ["Matchless", "DC30"],
    "bogner": ["Bogner", "Uberschall", "Ecstasy"],
    "diezel": ["Diezel", "VH4"],
    "engl": ["ENGL", "Powerball", "Savage"],
    "greenback": ["Greenback", "G12M"],
    "v30": ["V30", "Vintage 30"],
    "vintage 30": ["Vintage 30", "V30"],
    "g12h": ["G12H"],
    "alnico blue": ["Alnico Blue", "Blue"],
    "jensen": ["Jensen", "P12"],
}

# Maker names creators add or abbreviate freely; neither a hit nor a miss.
_BRANDS = {"ehx", "electro", "harmonix", "marshall", "fender", "vox", "mesa", "boogie", "boss", "ibanez",
           "maxon", "dunlop", "proco", "hiwatt", "orange", "peavey", "evh", "custom"}

# Common words that would match every title.
_STOP = {"the", "a", "an", "and", "with", "of", "amp", "amplifier", "head", "cab", "cabinet",
         "pedal", "guitar", "tone", "sound", "capture", "nam", "ir", "by", "for", "in", "on", "x"}


def tokens(text: str | None) -> set[str]:
    return {w for w in re.findall(r"[a-z0-9]+", (text or "").lower())
            if w not in _STOP and (len(w) > 1 or w.isdigit())}


def expand_queries(gear_name: str, queries: list[str] | None = None, limit: int = 4) -> list[str]:
    """Queries to try, most specific first: the given ones, the gear name,
    then aliases. Deduplicated case-insensitively."""
    out: list[str] = []
    low = gear_name.lower()
    candidates = list(queries or []) + [gear_name]
    for key, aliases in GEAR_ALIASES.items():
        if key in low:
            candidates += aliases
    seen: set[str] = set()
    for q in candidates:
        q = q.strip()
        if q and q.lower() not in seen:
            seen.add(q.lower())
            out.append(q)
    return out[:limit]


def score_tone(card: dict, wanted: str, gear: str | None = None) -> float:
    """How well a catalog tone card fits `wanted` (gear name + queries):
    word overlap with title/makes/tags dominates, popularity breaks ties."""
    want = tokens(wanted)
    # Model names decide; a maker name alone ("Electro-Harmonix") would
    # favour any other pedal of the same brand.
    want = (want - _BRANDS) or want
    if not want:
        return 0.0
    title = tokens(card.get("title"))
    meta = tokens(" ".join(card.get("makes") or []) + " " + " ".join(card.get("tags") or []))
    desc = tokens(card.get("description"))
    hits = len(want & title) * 3.0 + len(want & meta) * 2.0 + len(want & desc) * 0.5
    score = hits / len(want)
    # Title words the request did not ask for usually mean a different
    # circuit or variant ("Op-Amp", "Deluxe"); bass gear is the wrong voicing.
    extra = {w for w in title - want if not w.isdigit()} - _BRANDS
    score -= min(1.5, 0.4 * len(extra))
    if "bass" in title and "bass" not in want:
        score -= 1.5
    downloads = card.get("downloads") or 0
    favorites = card.get("favorites") or 0
    score += 0.15 * math.log10(1 + downloads) + 0.1 * math.log10(1 + favorites)
    if card.get("calibrated"):
        score += 0.2
    if gear and card.get("gear") == gear:
        score += 0.3
    # A NAM tone with no A2 model cannot load in the plugin.
    if str(card.get("format") or "").lower() == "nam" and card.get("a2_models_count") == 0:
        score -= 100.0
    return round(score, 3)


_NUM = re.compile(r"\d+(?:\.\d+)?")


def pick_variant(models: list[dict], hint: str | None) -> dict | None:
    """The model whose name best fits a hint like 'crunch', 'lead gain 7',
    'TS9 boosted'. Word overlap first, then closeness of the numbers (gain
    knob positions). None when nothing fits; callers fall back to the first."""
    if not models or not hint or not hint.strip():
        return None
    want = tokens(hint)
    want_nums = [float(n) for n in _NUM.findall(hint)]
    best, best_score = None, 0.0
    for m in models:
        name = str(m.get("name") or "")
        s = float(len(want & tokens(name)))
        nums = [float(n) for n in _NUM.findall(name)]
        if want_nums and nums:
            s += 1.0 / (1.0 + min(abs(a - b) for a in want_nums for b in nums))
        if s > best_score:
            best, best_score = m, s
    return best


def merge_bands(*band_lists: list[dict] | None) -> list[dict]:
    """Later lists win per band index."""
    by_index: dict[int, dict] = {}
    for bands in band_lists:
        for b in bands or []:
            if "index" in b:
                by_index[int(b["index"])] = dict(b)
    return [by_index[i] for i in sorted(by_index)]


# Signal order of the roles a reference rig can hold.
ROLE_ORDER = {"pedal": 0, "outboard": 1, "amp": 2, "amp-cab": 2, "cab": 3, "space": 4}


def order_components(components: list) -> list:
    """Stable sort into signal order (pedals, amp, cab, room)."""
    return sorted(components, key=lambda c: ROLE_ORDER.get(getattr(c, "role", None) or c.get("role"), 9))
