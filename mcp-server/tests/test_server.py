from tone3000_mcp import server


async def test_tools_registered():
    tools = await server.mcp.list_tools()
    names = {t.name for t in tools}
    assert {
        "search_tones", "get_tone", "load_tone", "get_current_rig", "set_block",
        "set_faceplate", "save_preset", "download_tone", "load_local_file", "night_mode",
        "list_snapshots", "save_snapshot", "recall_snapshot", "rename_snapshot", "clear_snapshot",
    } <= names


async def test_search_rejects_unknown_gear():
    out = await server.search_tones(query="x", gear=["banjo"])
    assert out["ok"] is False and "unknown gear" in out["error"]
