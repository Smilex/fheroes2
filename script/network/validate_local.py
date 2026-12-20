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

"""Local validation of networking features without an external peer.

Starts the bundled rendezvous/STUN/TURN server and fake UPnP/NAT-PMP routers,
then runs the GNS rendezvous, TURN relay, relay-disable, outage, reconnect and
port-mapping tests inside fheroes2.
"""

import argparse
import hashlib
import hmac
import http.server
import os
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
RENDEZVOUS_SCRIPT = REPO_ROOT / "script" / "network" / "rendezvous_server.py"
DEFAULT_MAP = REPO_ROOT / "maps" / "7_deserts.fh2m"

STUN_MAGIC_COOKIE = 0x2112A442


def pick_free_tcp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def pick_free_udp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("0.0.0.0", 0))
        return sock.getsockname()[1]


def get_local_ipv4():
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.connect(("192.0.2.1", 9))
            address = sock.getsockname()[0]
            if address and not address.startswith("127."):
                return address
    except OSError:
        pass
    try:
        address = socket.gethostbyname(socket.gethostname())
        if address and not address.startswith("127."):
            return address
    except OSError:
        pass
    return "127.0.0.1"


def wait_for_tcp(host, port, timeout, proc=None):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc is not None and proc.poll() is not None:
            raise RuntimeError("server exited early")
        try:
            with socket.create_connection((host, port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("timed out waiting for %s:%d" % (host, port))


def wait_for_file(path, timeout, proc=None):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc is not None and proc.poll() is not None:
            raise RuntimeError("test process exited before creating %s" % path)
        if path.is_file():
            return
        time.sleep(0.05)
    raise RuntimeError("timed out waiting for %s" % path)


class RendezvousServer:
    def __init__(self, extra_args=None, signaling_port=None, udp_port=None):
        self.signaling_port = signaling_port if signaling_port is not None else pick_free_tcp_port()
        self.udp_port = udp_port if udp_port is not None else pick_free_udp_port()
        self.extra_args = list(extra_args or [])
        self.log_file = tempfile.TemporaryFile(mode="w+b")
        command = [
            sys.executable,
            str(RENDEZVOUS_SCRIPT),
            "--bind",
            "0.0.0.0",
            "--signaling-port",
            str(self.signaling_port),
            "--udp-port",
            str(self.udp_port),
        ] + self.extra_args
        self.proc = subprocess.Popen(command, stdout=self.log_file, stderr=subprocess.STDOUT)
        try:
            wait_for_tcp("127.0.0.1", self.signaling_port, 5.0, self.proc)
            time.sleep(0.1)
        except Exception:
            self.stop()
            raise RuntimeError("unable to start rendezvous server:\n%s" % self.log_text())

    @property
    def endpoint(self):
        return "127.0.0.1:%d" % self.signaling_port

    def log_text(self):
        self.log_file.flush()
        self.log_file.seek(0)
        return self.log_file.read().decode("utf-8", "replace")

    def stop(self):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=3.0)
        self.proc = None

    def close(self):
        self.stop()
        self.log_file.close()


def run_order_test(binary, map_path, test_name, env_extra=None, timeout=60.0):
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    command = [str(binary), "--order-tests", str(map_path), "--test-filter", test_name]
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, timeout=timeout)
    if result.returncode != 0 or "0 failed" not in result.stdout:
        raise RuntimeError("test %s failed:\n%s" % (test_name, result.stdout))
    summary = [line for line in result.stdout.splitlines() if "[==========]" in line]
    print("  PASS %s%s" % (test_name, (": " + summary[-1]) if summary else ""))
    return result.stdout


class NatPmpServer:
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.running = True
        self.saw_map = False
        self.saw_delete = False
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        while self.running:
            try:
                data, addr = self.sock.recvfrom(1024)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) < 2 or data[0] != 0:
                continue
            if data[1] == 0:
                response = bytes([0, 128, 0, 0, 0, 0, 0, 1]) + socket.inet_aton("203.0.113.7")
            elif data[1] == 1 and len(data) >= 12:
                internal_port, suggested_port, lifetime = struct.unpack_from("!HHI", data, 4)
                if lifetime == 0:
                    self.saw_delete = True
                    external_port = 0
                else:
                    self.saw_map = True
                    external_port = suggested_port or internal_port
                response = struct.pack("!BBHIHHI", 0, 129, 0, 2, internal_port, external_port, lifetime)
            else:
                continue
            try:
                self.sock.sendto(response, addr)
            except OSError:
                pass

    def close(self):
        self.running = False
        self.thread.join(timeout=1.0)
        self.sock.close()


class FakeUpnpServer:
    def __init__(self):
        self.soap_actions = []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                if self.path != "/rootDesc.xml":
                    self.send_response(404)
                    self.end_headers()
                    return
                body = (
                    "<root><device><deviceList><device><serviceList><service>"
                    "<serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
                    "<controlURL>/control</controlURL>"
                    "</service></serviceList></device></deviceList></device></root>"
                ).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/xml")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(length)
                action = self.headers.get("SOAPAction", "")
                outer.soap_actions.append(action)
                if self.path != "/control" or not action:
                    self.send_response(404)
                    self.end_headers()
                    return
                if "AddPortMapping" in action:
                    response = (
                        b"<s:Envelope><s:Body><u:AddPortMappingResponse "
                        b'xmlns:u="urn:schemas-upnp-org:service:WANIPConnection:1"/></s:Body></s:Envelope>'
                    )
                elif "GetExternalIPAddress" in action:
                    response = (
                        b"<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
                        b"<NewExternalIPAddress>198.51.100.9</NewExternalIPAddress>"
                        b"</u:GetExternalIPAddressResponse></s:Body></s:Envelope>"
                    )
                elif "DeletePortMapping" in action:
                    response = b"<s:Envelope><s:Body><u:DeletePortMappingResponse/></s:Body></s:Envelope>"
                else:
                    self.send_response(400)
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Type", "text/xml")
                self.send_header("Content-Length", str(len(response)))
                self.end_headers()
                self.wfile.write(response)

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    @property
    def description_url(self):
        return "http://127.0.0.1:%d/rootDesc.xml" % self.port

    def close(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=1.0)


def stun_attr(attr_type, payload):
    padding = (4 - len(payload) % 4) % 4
    return struct.pack("!HH", attr_type, len(payload)) + payload + b"\x00" * padding


def stun_attr_string(attr_type, value):
    return stun_attr(attr_type, value.encode("utf-8"))


def stun_packet(message_type, transaction_id, attributes):
    body = b"".join(attributes)
    return struct.pack("!HHI", message_type, len(body), STUN_MAGIC_COOKIE) + transaction_id + body


def parse_stun(data):
    message_type, length, magic = struct.unpack_from("!HHI", data, 0)
    if magic != STUN_MAGIC_COOKIE:
        raise RuntimeError("invalid STUN magic cookie")
    attributes = []
    offset = 20
    end = min(len(data), 20 + length)
    while offset + 4 <= end:
        attr_type, attr_len = struct.unpack_from("!HH", data, offset)
        offset += 4
        value = data[offset : offset + attr_len]
        offset += attr_len + (4 - attr_len % 4) % 4
        attributes.append((attr_type, value))
    return message_type, attributes


def first_attr(attributes, attr_type):
    for current_type, value in attributes:
        if current_type == attr_type:
            return value
    return None


def parse_xor_address(transaction_id, value):
    if value is None or len(value) < 8:
        raise RuntimeError("missing XOR address")
    family = value[1]
    port = struct.unpack_from("!H", value, 2)[0] ^ (STUN_MAGIC_COOKIE >> 16)
    if family == 1:
        encoded = struct.unpack_from("!I", value, 4)[0] ^ STUN_MAGIC_COOKIE
        address = socket.inet_ntoa(struct.pack("!I", encoded))
    elif family == 2:
        xor_key = struct.pack("!I", STUN_MAGIC_COOKIE) + transaction_id
        address = socket.inet_ntop(socket.AF_INET6, bytes(a ^ b for a, b in zip(value[4:20], xor_key)))
    else:
        raise RuntimeError("unsupported address family")
    return address, port


def parse_error_code(attributes):
    value = first_attr(attributes, 0x0009)
    if value is None or len(value) < 4:
        raise RuntimeError("missing STUN error code")
    return value[2] * 100 + value[3], value[4:].decode("utf-8", "replace")


def authenticated_stun_packet(message_type, transaction_id, attributes, username, realm, nonce, password):
    body = b"".join(attributes) + stun_attr_string(0x0006, username) + stun_attr_string(0x0014, realm) + stun_attr_string(0x0015, nonce)
    prefix = struct.pack("!HHI", message_type, len(body) + 24, STUN_MAGIC_COOKIE) + transaction_id + body
    key = hashlib.md5(("%s:%s:%s" % (username, realm, password)).encode("utf-8")).digest()
    integrity = hmac.new(key, prefix, hashlib.sha1).digest()
    return prefix + stun_attr(0x0008, integrity)


def udp_stun_exchange(sock, address, packet, timeout=2.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        sock.sendto(packet, address)
        sock.settimeout(0.3)
        try:
            data, _ = sock.recvfrom(65535)
        except socket.timeout:
            continue
        return parse_stun(data)
    raise RuntimeError("timed out waiting for STUN/TURN response")


def check_signaling(port):
    host = socket.create_connection(("127.0.0.1", port), timeout=2.0)
    client = socket.create_connection(("127.0.0.1", port), timeout=2.0)
    host_file = host.makefile("rwb", buffering=0)
    client_file = client.makefile("rwb", buffering=0)
    try:
        host_file.write(b"HELLO localroom H host\n")
        if host_file.readline().strip() != b"OK":
            raise RuntimeError("signaling host handshake failed")
        client_file.write(b"HELLO localroom C c-test\n")
        if client_file.readline().strip() != b"OK":
            raise RuntimeError("signaling client handshake failed")
        host_file.write(b"SIGNAL c-test deadbeef\n")
        if client_file.readline().strip() != b"SIGNAL host deadbeef":
            raise RuntimeError("signaling host->client forwarding failed")
        client_file.write(b"SIGNAL host cafebabe\n")
        if host_file.readline().strip() != b"SIGNAL c-test cafebabe":
            raise RuntimeError("signaling client->host forwarding failed")
    finally:
        host_file.close()
        client_file.close()
        host.close()
        client.close()


def check_stun_turn(udp_port, username, password):
    address = ("127.0.0.1", udp_port)
    stun_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        transaction_id = os.urandom(12)
        message_type, attributes = udp_stun_exchange(stun_sock, address, stun_packet(0x0001, transaction_id, []))
        if message_type != 0x0101:
            raise RuntimeError("STUN binding did not return success")
        parse_xor_address(transaction_id, first_attr(attributes, 0x0020))

        transaction_id = os.urandom(12)
        allocate_attrs = [stun_attr(0x0019, struct.pack("!BBH", 17, 0, 0))]
        message_type, attributes = udp_stun_exchange(stun_sock, address, stun_packet(0x0003, transaction_id, allocate_attrs))
        if message_type != 0x0113:
            raise RuntimeError("unauthenticated TURN allocate did not request credentials")
        code, _ = parse_error_code(attributes)
        if code != 401:
            raise RuntimeError("unexpected unauthenticated TURN error %d" % code)
        realm = first_attr(attributes, 0x0014).decode("utf-8")
        nonce = first_attr(attributes, 0x0015).decode("utf-8")

        transaction_id = os.urandom(12)
        allocate_packet = authenticated_stun_packet(
            0x0003, transaction_id, allocate_attrs, username, realm, nonce, password
        )
        message_type, attributes = udp_stun_exchange(stun_sock, address, allocate_packet)
        if message_type != 0x0103:
            raise RuntimeError("authenticated TURN allocate failed")
        parse_xor_address(transaction_id, first_attr(attributes, 0x0016))

        transaction_id = os.urandom(12)
        refresh_packet = authenticated_stun_packet(
            0x0004,
            transaction_id,
            [stun_attr(0x000D, struct.pack("!I", 600))],
            username,
            realm,
            nonce,
            password,
        )
        message_type, attributes = udp_stun_exchange(stun_sock, address, refresh_packet)
        if message_type != 0x0104:
            raise RuntimeError("authenticated TURN refresh failed")
    finally:
        stun_sock.close()


def check_disable_relay(udp_port):
    address = ("127.0.0.1", udp_port)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        transaction_id = os.urandom(12)
        allocate_attrs = [stun_attr(0x0019, struct.pack("!BBH", 17, 0, 0))]
        message_type, attributes = udp_stun_exchange(sock, address, stun_packet(0x0003, transaction_id, allocate_attrs))
        if message_type != 0x0113:
            raise RuntimeError("TURN allocate was not rejected when relay disabled")
        code, reason = parse_error_code(attributes)
        if code != 403 or "Relay mode disabled" not in reason:
            raise RuntimeError("unexpected disable-relay response: %d %s" % (code, reason))
    finally:
        sock.close()


def run_outage_test(binary, map_path, base_env, room):
    signaling_port = pick_free_tcp_port()
    udp_port = pick_free_udp_port()
    with tempfile.TemporaryDirectory(prefix="fh2-net-outage-") as control_dir:
        server = RendezvousServer([], signaling_port, udp_port)
        log_file = tempfile.TemporaryFile(mode="w+b")
        env = os.environ.copy()
        env.update(base_env)
        env["FHEROES2_TEST_RENDEZVOUS"] = "127.0.0.1:%d" % signaling_port
        env["FHEROES2_TEST_RENDEZVOUS_ROOM"] = room
        env["FHEROES2_TEST_RENDEZVOUS_CONTROL_DIR"] = control_dir
        command = [str(binary), "--order-tests", str(map_path), "--test-filter", "state.network.gns_rendezvous_outage"]
        proc = subprocess.Popen(command, stdout=log_file, stderr=subprocess.STDOUT, env=env)
        try:
            control = pathlib.Path(control_dir)
            wait_for_file(control / "connected", 15.0, proc)
            server.stop()
            server.close()
            server = None
            (control / "server_stopped").write_text("1")
            wait_for_file(control / "outage_detected", 15.0, proc)
            server = RendezvousServer([], signaling_port, udp_port)
            returncode = proc.wait(timeout=30.0)
            log_file.flush()
            log_file.seek(0)
            output = log_file.read().decode("utf-8", "replace")
            if returncode != 0 or "0 failed" not in output:
                raise RuntimeError("outage test failed:\n%s" % output)
            print("  PASS state.network.gns_rendezvous_outage (server stopped and restarted)")
        except Exception:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=3.0)
            log_file.flush()
            log_file.seek(0)
            output = log_file.read().decode("utf-8", "replace")
            server_log = "" if server is None else server.log_text()
            raise RuntimeError("outage test failed:\n%s\nserver log:\n%s" % (output, server_log))
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=3.0)
            if server is not None:
                server.close()
            log_file.close()


def validate_port_mapping(binary, map_path):
    print("Local router port mapping (fake UPnP and NAT-PMP routers)")
    natpmp = NatPmpServer()
    upnp = FakeUpnpServer()
    env = {
        "FHEROES2_TEST_NATPMP_PORT": str(natpmp.port),
        "FHEROES2_TEST_UPNP_URL": upnp.description_url,
    }
    try:
        run_order_test(binary, map_path, "state.network.port_mapping_local_router", env)
    finally:
        natpmp.close()
        upnp.close()
    if not natpmp.saw_map or not natpmp.saw_delete:
        raise RuntimeError("NAT-PMP fake router did not observe map and delete requests")
    if not any("AddPortMapping" in action for action in upnp.soap_actions) or not any(
        "DeletePortMapping" in action for action in upnp.soap_actions
    ):
        raise RuntimeError("UPnP fake router did not observe add and delete requests")


def validate_rendezvous(binary, map_path):
    print("Rendezvous signaling, STUN/TURN, direct ICE, TURN relay and signaling outage")
    username = "fheroes"
    password = "secret"
    room = "local%d" % os.getpid()
    server_args = ["--username", username, "--password", password]
    server = RendezvousServer(server_args)
    try:
        check_signaling(server.signaling_port)
        check_stun_turn(server.udp_port, username, password)
        local_ipv4 = get_local_ipv4()
        env = {
            "FHEROES2_TEST_RENDEZVOUS": server.endpoint,
            "FHEROES2_TEST_RENDEZVOUS_ROOM": room,
            "FHEROES2_TEST_STUN_SERVER": "%s:%d" % (local_ipv4, server.udp_port),
            "FHEROES2_TEST_TURN_SERVER": "%s:%d" % (local_ipv4, server.udp_port),
            "FHEROES2_TEST_TURN_USER": username,
            "FHEROES2_TEST_TURN_PASSWORD": password,
        }
        run_order_test(binary, map_path, "state.network.gns_rendezvous_direct", env)
        run_order_test(binary, map_path, "state.network.gns_rendezvous_relay", env)
    finally:
        server.close()

    # Signaling outage during an active direct GNS connection.
    run_outage_test(binary, map_path, {}, "local%doutage" % os.getpid())


def validate_disabled_relay(binary, map_path):
    print("Rendezvous --disable-relay (direct works, relay denied)")
    room = "local%ddr" % os.getpid()
    server = RendezvousServer(["--disable-relay"])
    try:
        check_disable_relay(server.udp_port)
        local_ipv4 = get_local_ipv4()
        env = {
            "FHEROES2_TEST_RENDEZVOUS": server.endpoint,
            "FHEROES2_TEST_RENDEZVOUS_ROOM": room,
            "FHEROES2_TEST_STUN_SERVER": "%s:%d" % (local_ipv4, server.udp_port),
            "FHEROES2_TEST_TURN_SERVER": "%s:%d" % (local_ipv4, server.udp_port),
        }
        run_order_test(binary, map_path, "state.network.gns_rendezvous_direct", env)
        run_order_test(binary, map_path, "state.network.gns_rendezvous_disabled_relay", env)
    finally:
        server.close()


def main():
    parser = argparse.ArgumentParser(description="Validate fheroes2 networking locally without an external peer")
    parser.add_argument("--fheroes2", default=str(REPO_ROOT / "fheroes2"), help="Path to the GNS-enabled fheroes2 binary")
    parser.add_argument("--map", default=str(DEFAULT_MAP), help="Path to a headless test map")
    args = parser.parse_args()
    binary = pathlib.Path(args.fheroes2).resolve()
    map_path = pathlib.Path(args.map).resolve()
    if not binary.is_file():
        raise SystemExit("fheroes2 binary not found: %s" % binary)
    if not map_path.is_file():
        raise SystemExit("test map not found: %s" % map_path)

    validate_port_mapping(binary, map_path)
    validate_rendezvous(binary, map_path)
    validate_disabled_relay(binary, map_path)
    print("ALL LOCAL NETWORK VALIDATION PASSED")


if __name__ == "__main__":
    main()
