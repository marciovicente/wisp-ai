"""Provider labels and the board's main/extra subscription limits."""
from __future__ import annotations

NAMES = {"claude": "Claude", "codex": "Codex"}


def pack(provider: str, reading: dict, error: str = "") -> dict:
    # Claude may return several model-scoped windows with the same kind.
    bars = [{"id": f"{b['kind']}:{b['label']}", "l": b["label"], "p": b["pct"],
             "r": b["resets_in"], "s": b["severity"], "a": b["active"],
             "x": bool(b.get("expired")), "wm": b.get("window_mins"),
             "e": b.get("elapsed_pct") if b.get("elapsed_pct") is not None else -1}
            for b in reading.get("bars", [])]
    return {"provider": provider, "name": NAMES[provider], "limits": bars,
            "age_s": reading.get("age_s", -1), "source": reading.get("source", ""),
            "error": error or reading.get("error", ""),
            "peak": max((b["p"] for b in bars if not b["x"]), default=-1)}


def board_pages(groups: list) -> dict:
    """Stable main cards; model-specific and other windows live above them.

    Weekly is determined by Codex's actual duration, never by primary/secondary.
    Each page's freshness is its oldest reading, not the newest provider's.
    """
    main, extra = [], []
    for group in groups:
        provider = group["provider"]
        for bar in group["limits"]:
            if bar["x"]:
                continue
            kind = bar["id"].split(":", 1)[0]
            weekly = provider == "codex" and bar.get("wm") == 10080
            primary = (provider == "claude" and kind in ("weekly_all", "session")) or weekly
            # Keep bucket names when Codex exposes multiple separate quotas.
            label = bar["l"]
            if weekly:
                label = label[:-2] + "Weekly" if label.endswith("7d") else label
            full_label = f"{group['name']} {label}"
            wire = {k: bar[k] for k in ("p", "r", "s", "a", "e")}
            wire.update(l=full_label.encode("utf-8")[:23].decode("utf-8", "ignore"), pr=provider)
            rank = 0 if kind == "weekly_all" else 1 if kind == "session" else 2
            (main if primary else extra).append((rank, wire, group["age_s"]))
    main.sort(key=lambda entry: entry[0])
    # Preserve unusual plans that have no standard main window.
    if not main:
        main, extra = extra[:4], extra[4:]
    else:
        extra = main[4:] + extra
        main = main[:4]

    def age(entries):
        ages = [entry[2] for entry in entries]
        return max(ages) if ages and min(ages) >= 0 else -1

    extra = extra[:4]
    return {"lim": [entry[1] for entry in main], "lim_age": age(main),
            "lim_extra": [entry[1] for entry in extra], "lim_extra_age": age(extra),
            "peak": max((g["peak"] for g in groups), default=-1)}
