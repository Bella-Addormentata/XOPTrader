"""[CONFIG-WATCH] A Settings save keeps what changed in config.yaml outside it.

The Settings page reads config.yaml (with secrets.yaml over it) when it loads,
and a save writes back what it read with the page's edits on top. Until
2026-11-28 anything changed in the file in between -- by hand, by a script,
by a maintenance session -- was written over with the value the page had read:
an edit made beside a running GUI lasted until the next save, of anything.

:func:`keep_outside_edits` fixes a save up before it is written. Every value
that differs between the config the page read and the config on disk now, and
that the page itself did not edit, is taken from the disk. Where the page
edited the same value, the page's edit wins, and the caller says so.

Values are compared leaf by leaf. A mapping is compared key by key. A list of
mappings that each carry a distinct ``name`` (``pairs``) is compared item by
item, matched by name, so a pair switched off in the file and another pair
edited on the page both survive. Any other list is one value. The order of a
named list is not compared: a save keeps the page's order.
"""

from __future__ import annotations

import copy
from dataclasses import dataclass
from typing import Any


class _Missing:
    """The value at a path that is not there."""

    def __repr__(self) -> str:
        return "MISSING"


MISSING: Any = _Missing()


@dataclass(frozen=True)
class Named:
    """A step into a list of mappings: the item whose ``name`` is this."""

    name: str


#: A path to a value: mapping keys, and :class:`Named` steps into named lists.
Path = tuple


def dotted(path: Path) -> str:
    """A path as the log writes it: ``pairs[XCH/BYC].enabled``."""
    out = ""
    for step in path:
        if isinstance(step, Named):
            out += f"[{step.name}]"
        else:
            out += ("." if out else "") + str(step)
    return out or "(the whole file)"


def _named(value: Any) -> dict[str, dict] | None:
    """A list of mappings with distinct ``name``s, by name; None for any other value."""
    if not isinstance(value, list) or not value:
        return None
    items: dict[str, dict] = {}
    for item in value:
        if not isinstance(item, dict):
            return None
        name = item.get("name")
        if not isinstance(name, str) or not name or name in items:
            return None
        items[name] = item
    return items


def _same(first: Any, second: Any) -> bool:
    """Equal as config values: 1 and 1.0 are, True and 1 are not."""
    if isinstance(first, bool) or isinstance(second, bool):
        return isinstance(first, bool) and isinstance(second, bool) and first == second
    if isinstance(first, dict) and isinstance(second, dict):
        return first.keys() == second.keys() and all(_same(first[k], second[k]) for k in first)
    if isinstance(first, list) and isinstance(second, list):
        return len(first) == len(second) and all(
            _same(a, b) for a, b in zip(first, second, strict=True)
        )
    return bool(first == second)


def leaf_diffs(old: Any, new: Any, path: Path = ()) -> list[Path]:
    """The paths at which *new* differs from *old*: a value added, removed or changed."""
    if old is MISSING or new is MISSING:
        return [] if old is new else [path]
    if isinstance(old, dict) and isinstance(new, dict):
        found: list[Path] = []
        for key in [*old, *(k for k in new if k not in old)]:
            found += leaf_diffs(old.get(key, MISSING), new.get(key, MISSING), (*path, key))
        return found
    old_items, new_items = _named(old), _named(new)
    if old_items is not None and new_items is not None:
        found = []
        for name in [*old_items, *(n for n in new_items if n not in old_items)]:
            found += leaf_diffs(
                old_items.get(name, MISSING), new_items.get(name, MISSING), (*path, Named(name))
            )
        return found
    return [] if _same(old, new) else [path]


def _index(items: list, name: str) -> int:
    for idx, item in enumerate(items):
        if isinstance(item, dict) and item.get("name") == name:
            return idx
    return -1


def get_at(root: Any, path: Path) -> Any:
    """The value at *path* below *root*, or :data:`MISSING`."""
    node = root
    for step in path:
        if isinstance(step, Named):
            idx = _index(node, step.name) if isinstance(node, list) else -1
            if idx < 0:
                return MISSING
            node = node[idx]
        else:
            if not isinstance(node, dict) or step not in node:
                return MISSING
            node = node[step]
    return node


def set_at(root: Any, path: Path, value: Any) -> bool:
    """Put *value* at *path* below *root*, making the mappings on the way.

    False, and *root* unchanged, when the way is not there: an item a step
    names is missing, or a step meets a value that is not a mapping or list.
    """
    if not path:
        return False
    node = root
    for step, after in zip(path[:-1], path[1:], strict=True):
        if isinstance(step, Named):
            idx = _index(node, step.name) if isinstance(node, list) else -1
            if idx < 0:
                return False
            node = node[idx]
            continue
        if not isinstance(node, dict):
            return False
        if step not in node:
            node[step] = [] if isinstance(after, Named) else {}
        node = node[step]
    last = path[-1]
    if isinstance(last, Named):
        if not isinstance(node, list):
            return False
        idx = _index(node, last.name)
        if idx < 0:
            node.append(value)
        else:
            node[idx] = value
        return True
    if not isinstance(node, dict):
        return False
    node[last] = value
    return True


def del_at(root: Any, path: Path) -> None:
    """Remove the value at *path* below *root*, if it is there."""
    if not path:
        return
    parent = get_at(root, path[:-1])
    last = path[-1]
    if isinstance(last, Named):
        if isinstance(parent, list):
            idx = _index(parent, last.name)
            if idx >= 0:
                del parent[idx]
    elif isinstance(parent, dict):
        parent.pop(last, None)


def _overlap(first: Path, second: Path) -> bool:
    """Whether one path is the other or lies below it."""
    common = min(len(first), len(second))
    return first[:common] == second[:common]


def keep_outside_edits(
    result: dict[str, Any],
    *,
    loaded: dict[str, Any],
    on_disk: dict[str, Any],
    page_loaded: dict[str, Any],
    page_now: dict[str, Any],
) -> tuple[list[Path], list[Path]]:
    """Fix *result*, a save about to be written, up for what changed on disk since the page read it.

    *loaded* is the config the page read (or last saved), *on_disk* the config
    as it is now. *page_loaded* and *page_now* are the page's own values when
    it read the file and now: where they differ, the page was edited.

    Every path at which *on_disk* differs from *loaded* takes the disk's value
    in *result* (or leaves it, if the disk dropped it), unless one of the
    page's edits is at, above or below it: the page's edit wins there.

    Returns the outside changes kept and those the page's edits replaced.
    """
    outside = leaf_diffs(loaded, on_disk)
    if not outside:
        return [], []
    edits = leaf_diffs(page_loaded, page_now)
    kept: list[Path] = []
    replaced: list[Path] = []
    for path in outside:
        if any(_overlap(path, edit) for edit in edits):
            replaced.append(path)
            continue
        value = get_at(on_disk, path)
        if value is MISSING:
            del_at(result, path)
            kept.append(path)
        elif set_at(result, path, copy.deepcopy(value)):
            kept.append(path)
        else:
            replaced.append(path)
    return kept, replaced
