# SPDX-License-Identifier: GPL-3.0-only
"""Memory-related settings shared by the CLIP worker modules."""

import ctypes
import gc
import os


def low_memory():
    return os.environ.get("MORFPHOTO_LOW_MEMORY", "").strip().lower() in {"1", "true", "yes"}


def _bounded_int(name, default, minimum, maximum):
    try:
        value = int(os.environ.get(name, ""))
    except ValueError:
        return default
    return min(maximum, max(minimum, value))


def db_cache_pragma():
    """Private SQLite page cache of each CLIP connection."""
    megabytes = _bounded_int("MORFPHOTO_CLIP_DB_CACHE_MB", 4 if low_memory() else 32, 1, 1024)
    return f"PRAGMA cache_size = -{megabytes * 1024}"


def text_idle_seconds():
    """Unload the text model after this long without a search. 0 keeps it loaded."""
    return _bounded_int("MORFPHOTO_CLIP_TEXT_IDLE_SECONDS", 60 if low_memory() else 300, 0, 86400)


def release_memory():
    """Return freed heap pages to the system. A no-op outside glibc."""
    gc.collect()
    try:
        ctypes.CDLL(None).malloc_trim(0)
    except (AttributeError, OSError, TypeError):
        pass
