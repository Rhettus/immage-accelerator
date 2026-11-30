# SPDX-License-Identifier: GPL-3.0-only
"""Run the two required TLS processes under tini."""

import signal
import subprocess
import sys
import time


def main():
    stopping = False

    def stop(_signum, _frame):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    children = {}
    try:
        children["Immage Accelerator"] = subprocess.Popen(sys.argv[1:])
        children["Caddy"] = subprocess.Popen([
            "caddy", "run", "--config", "/etc/morfsystem/morfphoto/Caddyfile",
            "--adapter", "caddyfile",
        ])

        while not stopping:
            for name, child in children.items():
                status = child.poll()
                if status is not None:
                    if stopping:
                        return 0
                    print(f"Immage Accelerator: {name} exited ({status})", file=sys.stderr)
                    return status if status > 0 else 1
            time.sleep(0.1)
        return 0
    finally:
        for child in children.values():
            child.terminate()
        deadline = time.monotonic() + 5
        for child in children.values():
            try:
                child.wait(timeout=max(0, deadline - time.monotonic()))
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()


if __name__ == "__main__":
    sys.exit(main())
