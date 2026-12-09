"""Accept the three authentic Windows lab channels inside the disposable guest."""

from collections import Counter
from contextlib import ExitStack
import json
from pathlib import Path
import socket
import sys
from threading import Event
import time

import loopback_datagram_relay as relay
from relay_loopback_probe import launch_workers


def main():
    key_path = Path(sys.argv[1])
    key = bytes.fromhex(key_path.read_text(encoding="ascii").strip())
    key_path.unlink()
    if len(key) != 32:
        raise ValueError("missing relay authentication")

    errors, workers, counts, lifecycles = [], [], {}, {}
    stop = Event()
    expected = {channel for channel, _, _ in relay.UDP_CHANNELS}
    with ExitStack() as cleanup:
        listener = cleanup.enter_context(socket.socket(socket.AF_INET, socket.SOCK_STREAM))
        listener.bind((relay.GUEST, relay.TCP_HOP))
        listener.settimeout(16)
        listener.listen(len(expected))
        print("VN_WIN_GUEST:relay-listening", flush=True)
        for _ in range(len(expected)):
            incoming, sender = listener.accept()
            cleanup.enter_context(incoming)
            incoming.settimeout(4)
            if sender[0] != "10.0.2.2":
                raise RuntimeError("unrecognized inbound lab peer")
            channel = relay.authenticate_guest(incoming, key, expected)
            expected.remove(channel)
            incoming.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            counts[channel] = Counter()
            lifecycles[channel] = []
            workers.append(launch_workers(errors, relay.guest_channel,
                                          (channel, incoming, stop, counts[channel]), lifecycles[channel]))
        listener.close()
        print("VN_WIN_GUEST:relay-authenticated-three", flush=True)
        deadline = time.monotonic() + 115
        old_summary = None
        while time.monotonic() < deadline and any(worker.is_alive() for worker in workers):
            summary = {name: dict(counts[channel]) for channel, name, _ in relay.UDP_CHANNELS}
            if summary != old_summary:
                print("VN_WIN_GUEST:relay-summary:" + json.dumps(summary, sort_keys=True), flush=True)
                old_summary = summary
            if errors:
                raise RuntimeError(str(errors))
            time.sleep(1)
        stop.set()
        for worker in workers:
            worker.join(timeout=4.5)
        print("VN_WIN_GUEST:relay-workers:" + json.dumps(lifecycles, sort_keys=True), flush=True)


if __name__ == "__main__":
    main()
