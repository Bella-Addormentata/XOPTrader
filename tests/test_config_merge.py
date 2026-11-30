"""[CONFIG-WATCH] A Settings save keeps what changed in config.yaml beside the page.

``keep_outside_edits`` fixes a save up before it is written: a value that
changed in the file since the page read it, and that the page did not edit,
is the file's. These pin the comparison itself; tests/test_settings_outside_edits.py
pins it through the Settings page.
"""

from __future__ import annotations

import copy
import sys
from pathlib import Path

_REPO = Path(__file__).resolve().parents[1]
if str(_REPO) not in sys.path:
    sys.path.insert(0, str(_REPO))

from gui.services.config_merge import (  # noqa: E402
    MISSING,
    Named,
    del_at,
    dotted,
    get_at,
    keep_outside_edits,
    leaf_diffs,
    set_at,
)
from gui.services.config_split import deep_merge  # noqa: E402

LOADED = {
    "chia": {"wallet_host": "localhost", "wallet_port": 9256},
    "pairs": [
        {"name": "XCH/BYC", "enabled": True, "extra": 1},
        {"name": "XCH/DBX", "enabled": True},
    ],
    "options": {
        "limits": {"max_contracts": 96, "max_contracts_per_expiry": 4, "max_locked_xch": 100},
        "call_strikes_pct": [110, 120],
    },
    "strategy": {"tier_spacing": [0.01, 0.02]},
}

#: What the page shows: everything but ``strategy``, which it has no widget for.
PAGE = {key: copy.deepcopy(LOADED[key]) for key in ("chia", "pairs", "options")}


def _save(page_now: dict, on_disk: dict) -> tuple[dict, list, list]:
    """A save as the Settings page builds it: what it read, its values on top, the fix-up."""
    result = copy.deepcopy(LOADED)
    deep_merge(result, copy.deepcopy(page_now))
    kept, replaced = keep_outside_edits(
        result, loaded=LOADED, on_disk=on_disk, page_loaded=PAGE, page_now=page_now
    )
    return result, [dotted(p) for p in kept], [dotted(p) for p in replaced]


def test_values_are_compared_leaf_by_leaf_and_pairs_by_name() -> None:
    new = copy.deepcopy(LOADED)
    new["options"]["limits"]["max_locked_xch"] = 130
    new["pairs"][1]["enabled"] = False
    new["pairs"].append({"name": "BYC/wUSDC.b", "enabled": True})
    new["strategy"]["tier_spacing"] = [0.01, 0.03]
    del new["chia"]["wallet_port"]
    assert {dotted(p) for p in leaf_diffs(LOADED, new)} == {
        "chia.wallet_port",
        "pairs[XCH/DBX].enabled",
        "pairs[BYC/wUSDC.b]",
        "options.limits.max_locked_xch",
        "strategy.tier_spacing",
    }
    # The same settings in another order, or 100 written as 100.0, are no change...
    same = copy.deepcopy(LOADED)
    same["pairs"].reverse()
    same["options"]["limits"]["max_locked_xch"] = 100.0
    assert leaf_diffs(LOADED, same) == []
    # ...but true is not 1.
    flipped = copy.deepcopy(LOADED)
    flipped["pairs"][0]["enabled"] = 1
    assert [dotted(p) for p in leaf_diffs(LOADED, flipped)] == ["pairs[XCH/BYC].enabled"]


def test_an_outside_edit_survives_a_save_of_another_setting() -> None:
    page_now = copy.deepcopy(PAGE)
    page_now["chia"]["wallet_port"] = 19256
    on_disk = copy.deepcopy(LOADED)
    on_disk["options"]["limits"]["max_locked_xch"] = 130  # edited beside the page
    on_disk["pairs"][1]["enabled"] = False
    on_disk["strategy"]["tier_spacing"] = [0.01, 0.03]  # a key the page has no widget for

    result, kept, replaced = _save(page_now, on_disk)

    assert result["chia"]["wallet_port"] == 19256
    assert result["options"]["limits"]["max_locked_xch"] == 130
    assert result["pairs"][1] == {"name": "XCH/DBX", "enabled": False}
    assert result["strategy"]["tier_spacing"] == [0.01, 0.03]
    assert sorted(kept) == [
        "options.limits.max_locked_xch",
        "pairs[XCH/DBX].enabled",
        "strategy.tier_spacing",
    ]
    assert replaced == []


def test_where_both_changed_one_setting_the_page_wins_and_says_so() -> None:
    page_now = copy.deepcopy(PAGE)
    page_now["chia"]["wallet_port"] = 19256
    on_disk = copy.deepcopy(LOADED)
    on_disk["chia"]["wallet_port"] = 1111

    result, kept, replaced = _save(page_now, on_disk)

    assert result["chia"]["wallet_port"] == 19256
    assert kept == [] and replaced == ["chia.wallet_port"]


def test_a_setting_removed_or_added_outside_stays_so() -> None:
    on_disk = copy.deepcopy(LOADED)
    del on_disk["options"]["limits"]["max_contracts"]
    on_disk["options"]["limits"]["max_locked_quote"] = 80
    on_disk["monitoring"] = {"alerts": True}

    result, kept, replaced = _save(copy.deepcopy(PAGE), on_disk)

    assert result["options"]["limits"] == {
        "max_contracts_per_expiry": 4,
        "max_locked_xch": 100,
        "max_locked_quote": 80,
    }
    assert result["monitoring"] == {"alerts": True}
    assert replaced == []


def test_pairs_are_matched_by_name_not_by_position() -> None:
    # Outside: the pairs reordered, XCH/BYC switched off and a pair added.
    on_disk = copy.deepcopy(LOADED)
    on_disk["pairs"].reverse()
    on_disk["pairs"][1]["enabled"] = False  # XCH/BYC, now second
    on_disk["pairs"].append({"name": "BYC/wUSDC.b", "enabled": True})
    # The page: XCH/DBX switched off, in the order it read.
    page_now = copy.deepcopy(PAGE)
    page_now["pairs"][1]["enabled"] = False

    result, kept, replaced = _save(page_now, on_disk)

    assert result["pairs"] == [
        {"name": "XCH/BYC", "enabled": False, "extra": 1},
        {"name": "XCH/DBX", "enabled": False},
        {"name": "BYC/wUSDC.b", "enabled": True},
    ]
    assert sorted(kept) == ["pairs[BYC/wUSDC.b]", "pairs[XCH/BYC].enabled"]
    assert replaced == []


def test_a_page_edit_at_or_around_an_outside_change_wins() -> None:
    # The page replaced a whole list the file also changed...
    page_now = copy.deepcopy(PAGE)
    page_now["options"]["call_strikes_pct"] = [105]
    on_disk = copy.deepcopy(LOADED)
    on_disk["options"]["call_strikes_pct"] = [110, 130]
    result, _, replaced = _save(page_now, on_disk)
    assert result["options"]["call_strikes_pct"] == [105]
    assert replaced == ["options.call_strikes_pct"]

    # ...and removed a pair the file changed: it stays removed.
    page_now = copy.deepcopy(PAGE)
    page_now["pairs"] = page_now["pairs"][:1]
    on_disk = copy.deepcopy(LOADED)
    on_disk["pairs"][1]["enabled"] = False
    result, _, replaced = _save(page_now, on_disk)
    assert [p["name"] for p in result["pairs"]] == ["XCH/BYC"]
    assert replaced == ["pairs[XCH/DBX].enabled"]


def test_nothing_changed_outside_is_the_save_as_before() -> None:
    page_now = copy.deepcopy(PAGE)
    page_now["chia"]["wallet_port"] = 19256
    before = copy.deepcopy(LOADED)
    deep_merge(before, copy.deepcopy(page_now))
    result, kept, replaced = _save(page_now, copy.deepcopy(LOADED))
    assert result == before and kept == [] and replaced == []


def test_the_path_helpers() -> None:
    root = copy.deepcopy(LOADED)
    path = ("pairs", Named("XCH/DBX"), "enabled")
    assert get_at(root, path) is True
    assert get_at(root, ("pairs", Named("nope"), "enabled")) is MISSING
    assert set_at(root, ("a", "b", "c"), 1) and root["a"] == {"b": {"c": 1}}
    assert set_at(root, ("lists", Named("x")), {"name": "x"}) and root["lists"] == [{"name": "x"}]
    assert not set_at(root, ("pairs", Named("nope"), "enabled"), False), "no such pair to change"
    assert not set_at(root, ("chia", "wallet_port", "deeper"), 1), "a number is not a mapping"
    del_at(root, path)
    assert root["pairs"][1] == {"name": "XCH/DBX"}
    del_at(root, ("pairs", Named("XCH/BYC")))
    assert [p["name"] for p in root["pairs"]] == ["XCH/DBX"]
    assert dotted(("options", "limits", "max_locked_xch")) == "options.limits.max_locked_xch"
    assert dotted(path) == "pairs[XCH/DBX].enabled"
