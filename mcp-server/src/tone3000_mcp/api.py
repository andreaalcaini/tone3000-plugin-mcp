"""TONE3000 REST API v1 client (search, tone details, models, downloads).

Auth is a Bearer credential: a personal secret key (``t3k_cs_...``, made at
tone3000.com > Settings > API Keys) or an OAuth access token, read from
``T3K_API_KEY``. Search works anonymously for public tones but is heavily
rate-limited without one; downloading a model always needs it.
"""

from __future__ import annotations

import os
from dataclasses import dataclass
from typing import Any

import httpx

DEFAULT_ORIGIN = "https://www.tone3000.com"

# Gear values the catalog filters on (`gears` on /tones/search, `gear` on the
# profile listings and /tones/trending).
GEARS = ("amp-cab", "amp", "cab", "pedal", "outboard", "space", "experimental")
SORTS = ("best-match", "trending", "downloads-all-time", "newest", "oldest")
FORMATS = ("nam", "ir")

# Only A2 NAM models load in the plugin; without architecture=2 the API
# answers with legacy A1 models.
NAM_ARCHITECTURE = 2


class ApiError(RuntimeError):
    pass


@dataclass
class Tone3000Api:
    token: str | None = None
    origin: str = DEFAULT_ORIGIN
    timeout: float = 30.0

    @classmethod
    def from_env(cls) -> "Tone3000Api":
        return cls(
            token=os.environ.get("T3K_API_KEY") or os.environ.get("T3K_API_TOKEN") or None,
            origin=(os.environ.get("T3K_API_DOMAIN") or DEFAULT_ORIGIN).rstrip("/"),
        )

    # -- plumbing ---------------------------------------------------------

    def _headers(self) -> dict[str, str]:
        h = {"Accept": "application/json", "User-Agent": "tone3000-mcp"}
        if self.token:
            h["Authorization"] = f"Bearer {self.token}"
        return h

    async def get(self, path: str, params: dict[str, Any] | None = None) -> Any:
        clean = {k: v for k, v in (params or {}).items() if v not in (None, "", [])}
        try:
            async with httpx.AsyncClient(timeout=self.timeout, follow_redirects=True) as client:
                r = await client.get(f"{self.origin}/api/v1{path}", params=clean, headers=self._headers())
        except httpx.HTTPError as e:
            raise ApiError(f"TONE3000 is not reachable: {e}") from e
        if r.status_code == 401:
            raise ApiError("TONE3000 rejected the credential (401). Set T3K_API_KEY to a valid secret key.")
        if r.status_code == 429:
            raise ApiError("TONE3000 rate limit reached (429). Wait a minute and retry.")
        if r.status_code >= 400:
            raise ApiError(f"TONE3000 {path} failed: HTTP {r.status_code} {r.text[:300]}")
        return r.json()

    # -- endpoints --------------------------------------------------------

    async def search_tones(
        self,
        query: str = "",
        *,
        gears: list[str] | None = None,
        format: str | None = None,
        sort: str | None = None,
        tags: list[str] | None = None,
        makes: list[str] | None = None,
        creators: list[str] | None = None,
        calibrated: bool = False,
        verified: bool = False,
        page: int = 1,
        page_size: int = 10,
    ) -> dict:
        params: dict[str, Any] = {
            "query": query.strip(),
            "page": page,
            "page_size": max(1, min(page_size, 25)),
            "sort": sort,
            "gears": "_".join(gears or []),
            "format": format,
            "tags": "_".join(tags or []),
            "makes": "_".join(makes or []),
            "creators": ",".join(creators or []),
            "calibrated": "true" if calibrated else None,
            "verified": "true" if verified else None,
        }
        # IR tones have no architecture; every NAM-capable search asks for A2.
        if format != "ir":
            params["architecture"] = NAM_ARCHITECTURE
        return await self.get("/tones/search", params)

    async def trending(self, gear: str | None = None) -> dict:
        return await self.get("/tones/trending", {"gear": gear})

    async def profile_tones(self, which: str, query: str = "", gear: str | None = None, page_size: int = 20) -> dict:
        if which not in ("favorited", "downloaded", "created"):
            raise ValueError("which must be favorited, downloaded or created")
        return await self.get(f"/tones/{which}", {"query": query, "gear": gear, "page": 1, "page_size": page_size})

    async def get_tone(self, tone_id: int) -> dict:
        return await self.get(f"/tones/{tone_id}")

    async def list_models(self, tone_id: int, *, nam: bool, page_size: int = 300) -> list[dict]:
        params: dict[str, Any] = {"tone_id": tone_id, "page": 1, "page_size": page_size}
        if nam:
            params["architecture"] = NAM_ARCHITECTURE
        payload = await self.get("/models", params)
        return list(payload.get("data", []))

    async def download(self, model_url: str) -> bytes:
        if not self.token:
            raise ApiError("Downloading a model needs T3K_API_KEY (a TONE3000 secret key).")
        try:
            async with httpx.AsyncClient(timeout=120.0, follow_redirects=True) as client:
                r = await client.get(model_url, headers={"Authorization": f"Bearer {self.token}"})
        except httpx.HTTPError as e:
            raise ApiError(f"model download failed: {e}") from e
        if r.status_code >= 400:
            raise ApiError(f"model download failed: HTTP {r.status_code}")
        return r.content
