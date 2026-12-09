"""RFC 5545 iCalendar (.ics) & JSON 5-minute meeting warning watcher for open-dlight."""

from __future__ import annotations

import http.client
import json
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Any
from urllib.parse import urlparse
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError

from .mcp_server import AgentLampDriver

_WINDOWS_TZ_TO_IANA: dict[str, str] = {
    "UTC": "UTC",
    "Coordinated Universal Time": "UTC",
    "Eastern Standard Time": "America/New_York",
    "Central Standard Time": "America/Chicago",
    "Mountain Standard Time": "America/Denver",
    "US Mountain Standard Time": "America/Phoenix",
    "Pacific Standard Time": "America/Los_Angeles",
    "GMT Standard Time": "Europe/London",
    "W. Europe Standard Time": "Europe/Berlin",
    "Romance Standard Time": "Europe/Paris",
    "Central European Standard Time": "Europe/Warsaw",
    "India Standard Time": "Asia/Kolkata",
    "China Standard Time": "Asia/Shanghai",
    "Singapore Standard Time": "Asia/Singapore",
    "Tokyo Standard Time": "Asia/Tokyo",
    "AUS Eastern Standard Time": "Australia/Sydney",
}


def _resolve_tz(raw_name: str) -> ZoneInfo | None:
    cleaned = raw_name.strip().strip('"').strip("'")
    if not cleaned:
        return None
    iana = _WINDOWS_TZ_TO_IANA.get(cleaned, cleaned)
    try:
        return ZoneInfo(iana)
    except (ZoneInfoNotFoundError, KeyError, ValueError):
        return None


@dataclass(frozen=True, slots=True)
class CalendarEvent:
    """Normalized upcoming meeting instance."""

    uid: str
    summary: str
    start_utc: datetime
    is_cancelled: bool = False


def _unfold_ics_lines(ics_text: str) -> list[str]:
    out: list[str] = []
    for raw in ics_text.splitlines():
        if raw.startswith((" ", "\t")) and out:
            out[-1] += raw[1:]
        else:
            out.append(raw.rstrip("\r"))
    return out


def _parse_ics_dtstart(prop_params: str, raw_val: str) -> datetime | None:
    # Skip all-day events (`VALUE=DATE` exact token or 8-digit YYYYMMDD; allow `VALUE=DATE-TIME`)
    tokens = [tok.strip() for tok in prop_params.split(";") if tok.strip()]
    if any(tok.upper() == "VALUE=DATE" for tok in tokens) or "T" not in raw_val:
        return None

    tz: ZoneInfo | None = None
    for token in tokens:
        if token.upper().startswith("TZID="):
            tz = _resolve_tz(token.split("=", 1)[1])
            break

    clean = raw_val.strip()
    if clean.endswith("Z"):
        dt = datetime.strptime(clean[:-1], "%Y%m%dT%H%M%S").replace(tzinfo=UTC)
        return dt

    naive = datetime.strptime(clean[:15], "%Y%m%dT%H%M%S")
    aware = naive.replace(tzinfo=tz if tz is not None else UTC)
    return aware.astimezone(UTC)


def parse_ics_events(ics_text: str) -> list[CalendarEvent]:
    """Extract non-cancelled timed `VEVENT` entries from an RFC 5545 `.ics` calendar."""
    events: list[CalendarEvent] = []
    in_event = False
    uid = ""
    summary = "Meeting"
    dtstart: datetime | None = None
    cancelled = False

    for line in _unfold_ics_lines(ics_text):
        upper = line.upper()
        if upper == "BEGIN:VEVENT":
            in_event = True
            uid = ""
            summary = "Meeting"
            dtstart = None
            cancelled = False
            continue
        if upper == "END:VEVENT":
            if in_event and uid and dtstart is not None and not cancelled:
                events.append(CalendarEvent(uid=uid, summary=summary, start_utc=dtstart))
            in_event = False
            continue
        if not in_event or ":" not in line:
            continue

        head, val = line.split(":", 1)
        parts = head.split(";", 1)
        name = parts[0].upper()
        params = parts[1] if len(parts) > 1 else ""

        if name == "UID":
            uid = val.strip()
        elif name == "SUMMARY":
            summary = val.strip() or "Meeting"
        elif name == "STATUS" and val.strip().upper() == "CANCELLED":
            cancelled = True
        elif name == "DTSTART":
            dtstart = _parse_ics_dtstart(params, val)

    return events


def fetch_ics_url(url: str, *, timeout_s: float = 8.0) -> str:
    """Fetch an HTTPS `.ics` calendar feed fail-closed (`https://` only)."""
    parsed = urlparse(url)
    if parsed.scheme != "https" or not parsed.hostname:
        raise ValueError("Calendar ICS URL must use https:// with an explicit hostname")
    port = parsed.port or 443
    path = parsed.path or "/"
    if parsed.query:
        path = f"{path}?{parsed.query}"
    conn = http.client.HTTPSConnection(parsed.hostname, port, timeout=timeout_s)
    try:
        conn.request("GET", path)
        resp = conn.getresponse()
        body = resp.read().decode("utf-8", errors="replace")
        if resp.status >= 400:
            raise RuntimeError(f"ICS feed returned HTTP {resp.status}")
        return body
    finally:
        conn.close()


def parse_json_events(items: list[dict[str, Any]]) -> list[CalendarEvent]:
    """Parse Microsoft Graph (`outlook`) or Google Calendar JSON event objects."""
    out: list[CalendarEvent] = []
    for item in items:
        if item.get("isCancelled") is True or str(item.get("status", "")).lower() == "cancelled":
            continue
        uid = str(item.get("id") or item.get("iCalUId") or "")
        summary = str(item.get("subject") or item.get("summary") or "Meeting")
        start_field = item.get("start")
        raw_dt = ""
        start_tz: ZoneInfo | None = None
        if isinstance(start_field, dict):
            raw_dt = str(start_field.get("dateTime") or "")
            if start_field.get("timeZone"):
                start_tz = _resolve_tz(str(start_field["timeZone"]))
        elif isinstance(start_field, str):
            raw_dt = start_field
        if not uid or not raw_dt or "T" not in raw_dt:
            continue
        iso_norm = raw_dt.replace("Z", "+00:00")
        dt = datetime.fromisoformat(iso_norm)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=start_tz if start_tz is not None else UTC)
        out.append(CalendarEvent(uid=uid, summary=summary, start_utc=dt.astimezone(UTC)))
    return out


def check_and_alert_upcoming_meetings(
    events: list[CalendarEvent],
    driver: AgentLampDriver,
    *,
    now_utc: datetime | None = None,
    lead_minutes: float = 5.0,
    state_file: Path | None = None,
) -> list[dict[str, Any]]:
    """Trigger `meeting_warning_5m` once per meeting starting within `(0, lead_minutes]`."""
    now = now_utc if now_utc is not None else datetime.now(UTC)
    lead_delta = timedelta(minutes=max(0.5, lead_minutes))

    seen_keys: set[str] = set()
    if state_file is not None and state_file.exists():
        loaded = json.loads(state_file.read_text(encoding="utf-8"))
        if isinstance(loaded, list):
            seen_keys = {str(x) for x in loaded}

    triggered: list[dict[str, Any]] = []
    for ev in events:
        if ev.is_cancelled:
            continue
        delta = ev.start_utc - now
        if timedelta(seconds=0) < delta <= lead_delta:
            dedup_key = f"{ev.uid}@{int(ev.start_utc.timestamp())}"
            if dedup_key in seen_keys:
                continue
            seen_keys.add(dedup_key)
            lamp_res = driver.signal_event("meeting_warning_5m", cycles=3)
            triggered.append(
                {
                    "uid": ev.uid,
                    "summary": ev.summary,
                    "start_utc": ev.start_utc.isoformat(),
                    "minutes_until_start": round(delta.total_seconds() / 60.0, 2),
                    "lamp_response": lamp_res,
                }
            )

    if state_file is not None and triggered:
        state_file.parent.mkdir(parents=True, exist_ok=True)
        # Keep most recent 256 deduplication keys
        bounded = sorted(seen_keys)[-256:]
        state_file.write_text(json.dumps(bounded, indent=2) + "\n", encoding="utf-8")

    return triggered
