#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""The netphysd-flow job's no-cluster smoke of netphysd_flow, in two steps.

poke HOST UDP_PORT TCP_PORT: wait until the discovery listener accepts a connection, by when the UDP edge is
bound, then send the edge one datagram.

check DIRECTORY: read the JSON trace files netphysd_flow wrote there, print its events and every warning, and
fail unless the CA seeded itself from the OS, the edge served and received the datagram, and nothing logged
SevError.
"""
import glob
import json
import socket
import sys
import time

SEV_WARN_ALWAYS = 30
SEV_ERROR = 40
ACCEPT_DEADLINE_SECONDS = 20
EXPECTED_EVENTS = (
    "NetphysdFlowEphemeralCertificateAuthority",
    "NetphysdFlowServing",
    "NetphysdFlowStopping",
)
UNPRINTED_FIELDS = {"Severity", "Time", "DateTime", "Type", "Machine", "LogGroup", "Roles", "ThreadID", "ID"}


def poke(host, udp_port, tcp_port):
    deadline = time.monotonic() + ACCEPT_DEADLINE_SECONDS
    while True:
        try:
            socket.create_connection((host, tcp_port), timeout=1).close()
            break
        except OSError:
            if time.monotonic() > deadline:
                print(f"the discovery listener on {host}:{tcp_port} never accepted a connection")
                return 1
            time.sleep(0.1)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as edge:
        edge.sendto(bytes(1200), (host, udp_port))
    return 0


def check(directory):
    events = []
    for path in sorted(glob.glob(f"{directory}/trace.*.json")):
        with open(path) as trace:
            events.extend(json.loads(line) for line in trace if line.strip())
    for event in events:
        if event["Type"].startswith("NetphysdFlow") or int(event["Severity"]) >= SEV_WARN_ALWAYS:
            details = {key: value for key, value in event.items() if key not in UNPRINTED_FIELDS}
            print(event["Severity"], event["Type"], details)

    failures = []
    types = {event["Type"] for event in events}
    failures += [f"no {expected} event" for expected in EXPECTED_EVENTS if expected not in types]
    stopping = [event for event in events if event["Type"] == "NetphysdFlowStopping"]
    if stopping and int(stopping[-1]["DatagramsReceived"]) < 1:
        failures.append("the edge received no datagram")
    failures += [f"SevError: {event['Type']}" for event in events if int(event["Severity"]) >= SEV_ERROR]
    for failure in failures:
        print(failure)
    return 1 if failures else 0


def main(arguments):
    match arguments:
        case ["poke", host, udp_port, tcp_port]:
            return poke(host, int(udp_port), int(tcp_port))
        case ["check", directory]:
            return check(directory)
        case _:
            print(__doc__)
            return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
