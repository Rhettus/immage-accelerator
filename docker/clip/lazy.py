# SPDX-License-Identifier: GPL-3.0-only
"""A resource loaded on first use and released after an idle period."""

import threading
from contextlib import contextmanager


class LazyResource:
    def __init__(self, load, idle_seconds, released=None):
        self._load = load
        self._idle_seconds = idle_seconds
        self._released = released
        self._lock = threading.Lock()
        self._value = None
        self._users = 0
        self._timer = None

    @property
    def loaded(self):
        with self._lock:
            return self._value is not None

    @contextmanager
    def use(self):
        with self._lock:
            if self._timer is not None:
                self._timer.cancel()
                self._timer = None
            if self._value is None:
                self._value = self._load()
            self._users += 1
            value = self._value
        try:
            yield value
        finally:
            # Drop this frame's reference before the resource can be released.
            del value
            with self._lock:
                self._users -= 1
                if self._users == 0 and self._idle_seconds > 0:
                    timer = threading.Timer(self._idle_seconds, self._expire)
                    timer.args = (timer,)
                    timer.daemon = True
                    self._timer = timer
                    timer.start()

    def _expire(self, timer):
        with self._lock:
            # A cancelled timer may already be running; only the current one counts.
            if self._timer is not timer:
                return
            self._timer = None
            self._value = None
        if self._released is not None:
            self._released()
