#!/usr/bin/env python3

###########################################################################
#   fheroes2: https://github.com/ihhub/fheroes2                           #
#   Copyright (C) 2026                                                    #
#                                                                         #
#   This program is free software; you can redistribute it and/or modify  #
#   it under the terms of the GNU General Public License as published by  #
#   the Free Software Foundation; either version 2 of the License, or     #
#   (at your option) any later version.                                   #
#                                                                         #
#   This program is distributed in the hope that it will be useful,       #
#   but WITHOUT ANY WARRANTY; without even the implied warranty of        #
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         #
#   GNU General Public License for more details.                          #
#                                                                         #
#   You should have received a copy of the GNU General Public License     #
#   along with this program; if not, write to the                         #
#   Free Software Foundation, Inc.,                                       #
#   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             #
###########################################################################

"""Launch one host and N-1 client bot processes over GameNetworkingSockets.

Each process runs the real network host/client session. The script waits for
all processes, prints their logs, verifies zero exit codes, and checks that all
reported final state hashes match.
"""

import argparse
import pathlib
import re
import socket
import subprocess
import sys
import tempfile
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_MAP = REPO_ROOT / "maps" / "7_deserts.fh2m"
STATE_HASH_RE = re.compile(r"state hash (\d+)")


def pick_free_port():
    for _ in range(64):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as tcp_sock:
            tcp_sock.bind(("127.0.0.1", 0))
            port = tcp_sock.getsockname()[1]
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp_sock:
                udp_sock.bind(("127.0.0.1", port))
                return port
        except OSError:
            continue
    raise RuntimeError("unable to find a free network port")


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fheroes2", default=str(REPO_ROOT / "fheroes2"), help="Path to the GNS-enabled fheroes2 binary")
    parser.add_argument("--map", default=str(DEFAULT_MAP), help="Map file used by the host")
    parser.add_argument("--players", type=int, default=2, help="Total human bot players including host (2-6)")
    parser.add_argument("--days", type=int, default=3, help="Game days to simulate")
    parser.add_argument("--seed", type=int, default=12345, help="Deterministic bot/world seed")
    parser.add_argument("--port", type=int, default=0, help="Network port (0 chooses a free port)")
    parser.add_argument("--timeout", type=int, default=60, help="Per-process timeout in seconds")
    parser.add_argument("--drop-turn", type=int, default=0, help="Make each client drop connection before submitting orders on this 1-based turn")
    parser.add_argument("--drop-decision", action="store_true", help="Make each client drop connection before answering its first resolution prompt")
    parser.add_argument("--live-moves", action="store_true", help="Make clients submit hero movement as host-authoritative live moves")
    parser.add_argument("--live-delay-ms", type=int, default=250, help="Delay between client live moves in milliseconds")
    parser.add_argument("--no-log", action="store_true", help="Do not print full process logs")
    args = parser.parse_args()
    if args.players < 2 or args.players > 6:
        parser.error("--players must be between 2 and 6")
    if args.days <= 0:
        parser.error("--days must be positive")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    return args


def start_process(command, log_path):
    log_file = log_path.open("w", encoding="utf-8", errors="replace")
    process = subprocess.Popen(command, cwd=str(REPO_ROOT), stdout=log_file, stderr=subprocess.STDOUT, text=True)
    return process, log_file


def main():
    args = parse_args()
    binary = pathlib.Path(args.fheroes2).resolve()
    map_path = pathlib.Path(args.map)
    if not map_path.is_absolute():
        map_path = (REPO_ROOT / map_path).resolve()
    if not binary.is_file():
        print("fheroes2 binary not found: %s" % binary, file=sys.stderr)
        return 2
    if not map_path.is_file():
        print("map file not found: %s" % map_path, file=sys.stderr)
        return 2

    port = args.port if args.port > 0 else pick_free_port()
    log_dir = pathlib.Path(tempfile.mkdtemp(prefix="fheroes2_bot_"))
    run_id = "run"

    common = [
        "--bot-days",
        str(args.days),
        "--bot-seed",
        str(args.seed),
        "--bot-timeout",
        str(args.timeout),
    ]

    host_command = [
        str(binary),
        "--bot-host",
        str(map_path),
        "--bot-port",
        str(port),
        "--bot-players",
        str(args.players),
        "--bot-name",
        "HostBot",
    ] + common

    processes = []
    log_paths = []
    host_log = log_dir / ("%s_host.log" % run_id)
    log_paths.append(host_log)
    host_proc, host_file = start_process(host_command, host_log)
    processes.append((host_proc, host_file))

    host_ready = False
    ready_deadline = time.time() + 5.0
    while time.time() < ready_deadline and host_proc.poll() is None:
        host_file.flush()
        if host_log.is_file():
            host_text = host_log.read_text(encoding="utf-8", errors="replace")
            if "Network bot host listening" in host_text:
                host_ready = True
                break
        time.sleep(0.05)

    if not host_ready:
        if host_proc.poll() is None:
            host_proc.terminate()
            try:
                host_proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                host_proc.kill()
                host_proc.wait(timeout=3)
        host_file.close()
        host_text = host_log.read_text(encoding="utf-8", errors="replace") if host_log.is_file() else ""
        if not args.no_log:
            print("===== host (exit %s) =====" % host_proc.returncode)
            print(host_text)
        print("Network bot host did not become ready.", file=sys.stderr)
        return 1

    for index in range(2, args.players + 1):
        client_command = [
            str(binary),
            "--bot-join",
            "127.0.0.1",
            "--bot-port",
            str(port),
            "--bot-name",
            "Bot%d" % index,
        ] + common
        if args.drop_turn > 0:
            client_command += ["--bot-drop-turn", str(args.drop_turn)]
        if args.drop_decision:
            client_command.append("--bot-drop-decision")
        if args.live_moves:
            client_command.append("--bot-live-moves")
            client_command += ["--bot-live-delay-ms", str(args.live_delay_ms)]
        client_log = log_dir / ("%s_bot%d.log" % (run_id, index))
        log_paths.append(client_log)
        client_proc, client_file = start_process(client_command, client_log)
        processes.append((client_proc, client_file))

    deadline = time.time() + args.timeout + 15
    while time.time() < deadline and any(proc.poll() is None for proc, _ in processes):
        time.sleep(0.1)

    timed_out = any(proc.poll() is None for proc, _ in processes)
    if timed_out:
        for proc, _ in processes:
            if proc.poll() is None:
                proc.terminate()
        for proc, _ in processes:
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)

    for _, log_file in processes:
        log_file.close()

    outputs = []
    for (proc, _), log_path in zip(processes, log_paths):
        text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
        outputs.append((proc.returncode, text))

    hashes = []
    failed = timed_out
    for index, (returncode, text) in enumerate(outputs):
        role = "host" if index == 0 else "bot%d" % (index + 1)
        if not args.no_log:
            print("===== %s (exit %s) =====" % (role, returncode))
            print(text)
        elif returncode != 0:
            print("===== %s (exit %s) =====" % (role, returncode))
            print(text)
        if returncode != 0:
            failed = True
        match = STATE_HASH_RE.search(text)
        if match is not None:
            hashes.append(match.group(1))
        else:
            failed = True

    if len(set(hashes)) != 1 or len(hashes) != args.players:
        failed = True
        print("Final state hashes did not match across processes: %s" % hashes, file=sys.stderr)
    else:
        print("All %d network bot players finished with matching state hash %s on port %d." % (args.players, hashes[0], port))

    if timed_out:
        print("Timed out waiting for network bot processes.", file=sys.stderr)

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
