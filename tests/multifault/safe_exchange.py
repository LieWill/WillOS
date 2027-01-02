"""Single-shot business commands with one bounded read-only serial flush.

Firmware parses commands serially. STAT is the only additional command this
helper may send, and it never substitutes a STAT for the original result.
When a flush is required, both the original rows and the extra snapshot are
consumed before proceeding; missing/ambiguous rows are terminal.
"""
import re
import time


class Exchange:
    def __init__(self, link, command, *, timeout=40.0, flush_after=2.7):
        self.link = link
        self.command = command
        self.timeout = timeout
        self.flush_after = flush_after
        self.after = link.send(command)
        self.deadline = time.monotonic() + timeout
        self.flush_start = None
        self.last_index = self.after - 1

    def _remaining(self):
        seconds = self.deadline - time.monotonic()
        if seconds <= 0:
            raise TimeoutError(f"exchange expired: {self.command}")
        return seconds

    def _locate(self, pattern, *, after, limit):
        # Link.wait detects terminal firmware failure messages, asserts and
        # panics. Then locate the exact consumed row under its reader lock.
        self.link.wait(pattern, after=after, timeout=limit)
        rx = re.compile(pattern)
        with self.link.cv:
            for i in range(after, len(self.link.data)):
                if m := rx.search(self.link.data[i]):
                    return i, self.link.data[i]
        raise RuntimeError("serial result vanished")

    def _flush_once(self, pattern):
        if self.flush_start is not None:
            raise TimeoutError(f"missing result after read-only flush: {pattern}")
        self._remaining()
        self.link.event("mf_readonly_flush", original=self.command, expected=pattern)
        self.flush_start = self.link.send("STAT")

    def wait(self, pattern, *, after=None):
        """Return original result row; all waits share one deadline/flush."""
        after = self.after if after is None else after
        limit = self._remaining()
        if self.flush_start is None:
            limit = min(self.flush_after, limit)
        try:
            i, row = self._locate(pattern, after=after, limit=limit)
        except TimeoutError:
            self._flush_once(pattern)
            i, row = self._locate(pattern, after=after, limit=self._remaining())
        self.last_index = max(self.last_index, i)
        return row

    def finish(self):
        """Consume additional STAT response, not a prior command's snapshot."""
        if self.flush_start is None:
            return None
        start = max(self.last_index + 1, self.flush_start)
        i, row = self._locate(r"^FULL NET .*", after=start, limit=self._remaining())
        self.last_index = i
        self.link.event("mf_readonly_flush_resolved", original=self.command)
        return row


def last_observed(link):
    """No I/O: retain already received, redacted last telemetry and lines."""
    with link.cv:
        rows = list(link.data)
    return {
        "last_line": rows[-1] if rows else None,
        "last_snapshot": next((r for r in reversed(rows) if r.startswith("FULL NET ")), None),
        "last_result": next((r for r in reversed(rows) if r.startswith(("FULL MFCASE ", "FULL MFSET ", "FULL MFSTALE "))), None),
        "tail": rows[-16:],
    }
