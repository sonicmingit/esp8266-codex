"""Export only plan and quota fields from an Antigravity CLI statusLine payload."""

import json
import math
import os
from datetime import datetime, timedelta, timezone
from pathlib import Path
import sys
from tempfile import NamedTemporaryFile


def number(value, maximum=math.inf):
    if type(value) in (int, float) and 0 <= value <= maximum and math.isfinite(value):
        return value
    return None


def reset_at(quota, now):
    value = quota.get("reset_time")
    if isinstance(value, str):
        try:
            timestamp = datetime.fromisoformat(value.replace("Z", "+00:00"))
            if timestamp.tzinfo is not None:
                return timestamp.astimezone(timezone.utc).isoformat()
        except (ValueError, OverflowError):
            pass
    seconds = number(quota.get("reset_in_seconds"), 365 * 24 * 3600)
    return (now + timedelta(seconds=seconds)).isoformat() if seconds is not None else None


def export(path, payload):
    raw_quotas = payload.get("quota")
    if not isinstance(raw_quotas, dict):
        return
    now = datetime.now(timezone.utc)
    quotas = {}
    for key, quota in raw_quotas.items():
        if not isinstance(quota, dict):
            continue
        fraction = number(quota.get("remaining_fraction"), 1)
        amount = number(quota.get("remaining_amount"))
        disabled = quota.get("disabled") is True
        reset = reset_at(quota, now)
        if fraction is not None or amount is not None or reset is not None or disabled:
            quotas[key] = dict(
                remainingFraction=fraction, remainingAmount=amount, resetAt=reset, disabled=disabled
            )
    if not quotas:
        return

    tier = payload.get("plan_tier")
    snapshot = dict(
        planTier=tier if isinstance(tier, str) else None, capturedAt=now.isoformat(), quotas=quotas
    )
    with NamedTemporaryFile(mode="w", encoding="utf-8", dir=path.parent, delete=False) as file:
        temporary = Path(file.name)
        try:
            json.dump(snapshot, file)
            file.close()
            os.replace(temporary, path)
        finally:
            temporary.unlink(missing_ok=True)


if __name__ == "__main__":
    export(Path(sys.argv[1]).expanduser(), json.load(sys.stdin))
