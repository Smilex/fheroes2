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

"""Rendezvous, signaling and STUN/TURN helper server for fheroes2 networking.

Players behind NAT connect outbound to the TCP signaling port. The game uses
GameNetworkingSockets ICE with the STUN and TURN services on the UDP port to
establish a direct peer-to-peer connection or, when direct NAT traversal is
not possible, to relay the encrypted GameNetworkingSockets traffic.
"""

import argparse
import hashlib
import hmac
import os
import re
import select
import socket
import socketserver
import struct
import sys
import threading
import time

STUN_MAGIC_COOKIE = 0x2112A442
MAX_SIGNAL_LINE = 256 * 1024
VALID_NAME = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")

MSG_BINDING_REQUEST = 0x0001
MSG_BINDING_SUCCESS = 0x0101
MSG_ALLOCATE_REQUEST = 0x0003
MSG_ALLOCATE_SUCCESS = 0x0103
MSG_ALLOCATE_ERROR = 0x0113
MSG_REFRESH_REQUEST = 0x0004
MSG_REFRESH_SUCCESS = 0x0104
MSG_REFRESH_ERROR = 0x0114
MSG_CREATE_PERMISSION_REQUEST = 0x0008
MSG_CREATE_PERMISSION_SUCCESS = 0x0108
MSG_CREATE_PERMISSION_ERROR = 0x0118
MSG_SEND_INDICATION = 0x0016
MSG_DATA_INDICATION = 0x0017

ATTR_USERNAME = 0x0006
ATTR_MESSAGE_INTEGRITY = 0x0008
ATTR_ERROR_CODE = 0x0009
ATTR_LIFETIME = 0x000D
ATTR_XOR_PEER_ADDRESS = 0x0012
ATTR_DATA = 0x0013
ATTR_REALM = 0x0014
ATTR_NONCE = 0x0015
ATTR_XOR_RELAYED_ADDRESS = 0x0016
ATTR_REQUESTED_TRANSPORT = 0x0019
ATTR_XOR_MAPPED_ADDRESS = 0x0020

DEFAULT_TURN_LIFETIME = 600
turn_realm = "fheroes2"
turn_nonce = os.urandom(16).hex()
turn_hmac_key = None
turn_username = ""
external_address = None
relay_mode_disabled = False


def log(message):
    print(message, flush=True)


# ---------------------------------------------------------------------------
# TCP signaling server
# ---------------------------------------------------------------------------


class SignalingPeer:
    def __init__(self, request, room_name, role, peer_id):
        self.request = request
        self.room_name = room_name
        self.role = role
        self.peer_id = peer_id
        self.write_lock = threading.Lock()
        self.closed = False

    def send_line(self, line):
        data = line.encode("ascii")
        with self.write_lock:
            if self.closed:
                return
            try:
                self.request.sendall(data)
            except OSError:
                self.closed = True


class SignalingRoom:
    def __init__(self):
        self.host = None
        self.clients = {}


class SignalingState:
    def __init__(self):
        self.lock = threading.Lock()
        self.rooms = {}


SIGNALING_STATE = SignalingState()


class SignalingHandler(socketserver.StreamRequestHandler):
    def setup(self):
        socketserver.StreamRequestHandler.setup(self)
        try:
            self.request.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        except OSError:
            pass

    def handle(self):
        peer = None
        sender_id = None
        room_name = None
        try:
            intro = self.rfile.readline(1024)
            if not intro:
                return
            parts = intro.decode("ascii", "ignore").strip().split()
            if len(parts) != 4 or parts[0] != "HELLO":
                return
            room_name = parts[1]
            role = parts[2]
            peer_id = parts[3]
            if role not in ("H", "C") or not VALID_NAME.match(room_name) or not VALID_NAME.match(peer_id):
                return

            peer = SignalingPeer(self.request, room_name, role, peer_id)
            sender_id = "host" if role == "H" else peer_id
            replaced = None
            with SIGNALING_STATE.lock:
                room = SIGNALING_STATE.rooms.setdefault(room_name, SignalingRoom())
                if role == "H":
                    replaced = room.host
                    room.host = peer
                else:
                    replaced = room.clients.get(peer_id)
                    room.clients[peer_id] = peer
            if replaced is not None and replaced is not peer:
                with replaced.write_lock:
                    replaced.closed = True
                    try:
                        replaced.request.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                    try:
                        replaced.request.close()
                    except OSError:
                        pass

            peer.send_line("OK\n")

            while True:
                line = self.rfile.readline(MAX_SIGNAL_LINE + 1)
                if not line:
                    break
                if len(line) > MAX_SIGNAL_LINE:
                    break
                text = line.decode("ascii", "ignore").strip()
                if not text:
                    continue
                parts = text.split()
                if len(parts) != 3 or parts[0] != "SIGNAL":
                    continue
                destination = parts[1]
                payload = parts[2]
                if not payload or len(payload) % 2 != 0:
                    continue
                if any(c not in "0123456789abcdefABCDEF" for c in payload):
                    continue

                target = None
                with SIGNALING_STATE.lock:
                    room = SIGNALING_STATE.rooms.get(room_name)
                    if room is None:
                        break
                    if role == "H":
                        if destination == "host":
                            continue
                        target = room.clients.get(destination)
                    else:
                        target = room.host
                if target is not None:
                    target.send_line("SIGNAL %s %s\n" % (sender_id, payload))
        finally:
            if peer is not None:
                with SIGNALING_STATE.lock:
                    room = SIGNALING_STATE.rooms.get(room_name)
                    if room is not None:
                        if room.host is peer:
                            room.host = None
                        if room.clients.get(sender_id) is peer:
                            del room.clients[sender_id]
                        if room.host is None and not room.clients:
                            del SIGNALING_STATE.rooms[room_name]
            try:
                self.request.close()
            except OSError:
                pass


class SignalingTCPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


def start_signaling_server(bind_address, port):
    address_family = socket.AF_INET6 if ":" in bind_address else socket.AF_INET

    class BoundSignalingTCPServer(SignalingTCPServer):
        pass

    BoundSignalingTCPServer.address_family = address_family
    server = BoundSignalingTCPServer((bind_address, port), SignalingHandler)
    log("Signaling server listening on %s:%d (TCP)" % (bind_address, port))
    thread = threading.Thread(target=server.serve_forever, name="signaling-server", daemon=True)
    thread.start()
    return server


# ---------------------------------------------------------------------------
# STUN / TURN helpers
# ---------------------------------------------------------------------------


def build_attr(attr_type, payload):
    padding = (4 - len(payload) % 4) % 4
    return struct.pack("!HH", attr_type, len(payload)) + payload + b"\x00" * padding


def build_str_attr(attr_type, value):
    return build_attr(attr_type, value.encode("utf-8"))


def build_xor_addr_attr(attr_type, address, port, transaction_id):
    xport = port ^ (STUN_MAGIC_COOKIE >> 16)
    if ":" in address:
        raw = socket.inet_pton(socket.AF_INET6, address)
        xor_key = struct.pack("!I", STUN_MAGIC_COOKIE) + transaction_id
        xraw = bytes(a ^ b for a, b in zip(raw, xor_key))
        body = struct.pack("!BBH", 0, 2, xport) + xraw
    else:
        raw = socket.inet_aton(address)
        xip = struct.unpack("!I", raw)[0] ^ STUN_MAGIC_COOKIE
        body = struct.pack("!BBHI", 0, 1, xport, xip)
    return build_attr(attr_type, body)


def build_error_attr(code, reason):
    body = struct.pack("!BBBB", 0, 0, code // 100, code % 100) + reason
    return build_attr(ATTR_ERROR_CODE, body)


def build_response(message_type, transaction_id, *attributes):
    body = b"".join(attributes)
    return struct.pack("!HHI", message_type, len(body), STUN_MAGIC_COOKIE) + transaction_id + body


def parse_attrs(data):
    attrs = []
    offset = 20
    while offset + 4 <= len(data):
        attr_type, attr_len = struct.unpack_from("!HH", data, offset)
        offset += 4
        if offset + attr_len > len(data):
            break
        attrs.append((attr_type, data[offset : offset + attr_len]))
        offset += attr_len + (4 - attr_len % 4) % 4
    return attrs


def get_attr(attrs, attr_type):
    for current_type, value in attrs:
        if current_type == attr_type:
            return value
    return None


def decode_xor_addr(value, transaction_id):
    if value is None or len(value) < 4:
        return None, None
    family = value[1]
    port = struct.unpack_from("!H", value, 2)[0] ^ (STUN_MAGIC_COOKIE >> 16)
    if family == 1 and len(value) >= 8:
        raw = struct.unpack_from("!I", value, 4)[0] ^ STUN_MAGIC_COOKIE
        return socket.inet_ntoa(struct.pack("!I", raw)), port
    if family == 2 and len(value) >= 20:
        xor_key = struct.pack("!I", STUN_MAGIC_COOKIE) + transaction_id
        raw = bytes(a ^ b for a, b in zip(value[4:20], xor_key))
        return socket.inet_ntop(socket.AF_INET6, raw), port
    return None, None


def check_turn_auth(sock, data, attrs, transaction_id, client_addr, error_type):
    if turn_hmac_key is None:
        return True
    username = get_attr(attrs, ATTR_USERNAME)
    realm = get_attr(attrs, ATTR_REALM)
    nonce = get_attr(attrs, ATTR_NONCE)
    mi_pos = None
    offset = 20
    while offset + 4 <= len(data):
        attr_type, attr_len = struct.unpack_from("!HH", data, offset)
        if attr_type == ATTR_MESSAGE_INTEGRITY:
            mi_pos = offset
            break
        offset += 4 + attr_len + (4 - attr_len % 4) % 4
    if username is None or realm is None or nonce is None or mi_pos is None:
        send_401(sock, transaction_id, client_addr, error_type)
        return False
    prefix = bytearray(data[:mi_pos])
    struct.pack_into("!H", prefix, 2, mi_pos - 20 + 24)
    expected = hmac.new(turn_hmac_key, bytes(prefix), hashlib.sha1).digest()
    actual = data[mi_pos + 4 : mi_pos + 24]
    if len(actual) != 20 or not hmac.compare_digest(actual, expected):
        send_401(sock, transaction_id, client_addr, error_type)
        return False
    if username.decode("utf-8", "ignore") != turn_username:
        send_401(sock, transaction_id, client_addr, error_type)
        return False
    return True


def send_401(sock, transaction_id, client_addr, error_type):
    attrs = [
        build_error_attr(401, b"Unauthorized"),
        build_str_attr(ATTR_REALM, turn_realm),
        build_str_attr(ATTR_NONCE, turn_nonce),
    ]
    sock.sendto(build_response(error_type, transaction_id, *attrs), client_addr)


class Allocation:
    def __init__(self, relay_sock, relay_host, relay_port, server_sock, client_addr, lifetime):
        self.relay_sock = relay_sock
        self.relay_host = relay_host
        self.relay_port = relay_port
        self.server_sock = server_sock
        self.client_addr = client_addr
        self.permissions = set()
        self.expiry = time.monotonic() + lifetime

    def expired(self):
        return time.monotonic() > self.expiry


allocations = {}
relay_sockets = {}


def local_address_toward(sock, peer_addr):
    try:
        probe = socket.socket(sock.family, socket.SOCK_DGRAM)
        probe.connect(peer_addr)
        address = probe.getsockname()[0]
        probe.close()
        return address
    except OSError:
        bound = sock.getsockname()[0]
        if bound not in ("0.0.0.0", "::"):
            return bound
        return "127.0.0.1" if sock.family == socket.AF_INET else "::1"


def delete_allocation(key):
    allocation = allocations.pop(key, None)
    if allocation is not None:
        relay_sockets.pop(allocation.relay_sock, None)
        try:
            allocation.relay_sock.close()
        except OSError:
            pass


def handle_binding_request(sock, data, addr):
    transaction_id = data[8:20]
    attr = build_xor_addr_attr(ATTR_XOR_MAPPED_ADDRESS, addr[0], addr[1], transaction_id)
    sock.sendto(build_response(MSG_BINDING_SUCCESS, transaction_id, attr), addr)


def handle_allocate_request(sock, data, addr):
    transaction_id = data[8:20]
    if relay_mode_disabled:
        sock.sendto(build_response(MSG_ALLOCATE_ERROR, transaction_id, build_error_attr(403, b"Relay mode disabled")), addr)
        return
    attrs = parse_attrs(data)
    if not check_turn_auth(sock, data, attrs, transaction_id, addr, MSG_ALLOCATE_ERROR):
        return
    requested_transport = get_attr(attrs, ATTR_REQUESTED_TRANSPORT)
    if requested_transport is not None and (len(requested_transport) < 4 or requested_transport[0] != 17):
        sock.sendto(build_response(MSG_ALLOCATE_ERROR, transaction_id, build_error_attr(442, b"Unsupported Transport")), addr)
        return
    key = (addr[0], addr[1])
    if key in allocations and not allocations[key].expired():
        sock.sendto(build_response(MSG_ALLOCATE_ERROR, transaction_id, build_error_attr(437, b"Allocation Mismatch")), addr)
        return
    if key in allocations:
        delete_allocation(key)

    relay_bind_host = local_address_toward(sock, addr)
    relay_host = external_address or relay_bind_host
    family = socket.AF_INET6 if ":" in relay_host else socket.AF_INET
    relay_sock = socket.socket(family, socket.SOCK_DGRAM)
    relay_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if family == socket.AF_INET6:
        relay_sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
    bind_host = ("::" if family == socket.AF_INET6 else "0.0.0.0") if external_address else relay_bind_host
    relay_sock.bind((bind_host, 0))
    relay_port = relay_sock.getsockname()[1]
    allocation = Allocation(relay_sock, relay_host, relay_port, sock, addr, DEFAULT_TURN_LIFETIME)
    allocations[key] = allocation
    relay_sockets[relay_sock] = allocation

    attrs_out = [
        build_xor_addr_attr(ATTR_XOR_RELAYED_ADDRESS, relay_host, relay_port, transaction_id),
        build_xor_addr_attr(ATTR_XOR_MAPPED_ADDRESS, addr[0], addr[1], transaction_id),
        build_attr(ATTR_LIFETIME, struct.pack("!I", DEFAULT_TURN_LIFETIME)),
    ]
    sock.sendto(build_response(MSG_ALLOCATE_SUCCESS, transaction_id, *attrs_out), addr)


def handle_refresh_request(sock, data, addr):
    transaction_id = data[8:20]
    attrs = parse_attrs(data)
    if not check_turn_auth(sock, data, attrs, transaction_id, addr, MSG_REFRESH_ERROR):
        return
    allocation = allocations.get((addr[0], addr[1]))
    if allocation is None or allocation.expired():
        sock.sendto(build_response(MSG_REFRESH_ERROR, transaction_id, build_error_attr(437, b"No Allocation")), addr)
        return
    lifetime_data = get_attr(attrs, ATTR_LIFETIME)
    lifetime = struct.unpack("!I", lifetime_data)[0] if lifetime_data and len(lifetime_data) >= 4 else DEFAULT_TURN_LIFETIME
    if lifetime == 0:
        delete_allocation((addr[0], addr[1]))
    else:
        allocation.expiry = time.monotonic() + lifetime
    sock.sendto(build_response(MSG_REFRESH_SUCCESS, transaction_id, build_attr(ATTR_LIFETIME, struct.pack("!I", lifetime))), addr)


def handle_create_permission_request(sock, data, addr):
    transaction_id = data[8:20]
    attrs = parse_attrs(data)
    if not check_turn_auth(sock, data, attrs, transaction_id, addr, MSG_CREATE_PERMISSION_ERROR):
        return
    allocation = allocations.get((addr[0], addr[1]))
    if allocation is None or allocation.expired():
        sock.sendto(build_response(MSG_CREATE_PERMISSION_ERROR, transaction_id, build_error_attr(437, b"No Allocation")), addr)
        return
    for peer_value in (value for attr_type, value in attrs if attr_type == ATTR_XOR_PEER_ADDRESS):
        peer_ip, _ = decode_xor_addr(peer_value, transaction_id)
        if peer_ip:
            allocation.permissions.add(peer_ip)
    sock.sendto(build_response(MSG_CREATE_PERMISSION_SUCCESS, transaction_id), addr)


def handle_send_indication(sock, data, addr):
    transaction_id = data[8:20]
    allocation = allocations.get((addr[0], addr[1]))
    if allocation is None or allocation.expired():
        return
    attrs = parse_attrs(data)
    peer_value = get_attr(attrs, ATTR_XOR_PEER_ADDRESS)
    payload = get_attr(attrs, ATTR_DATA)
    if peer_value is None or payload is None:
        return
    peer_ip, peer_port = decode_xor_addr(peer_value, transaction_id)
    if peer_ip is None or peer_ip not in allocation.permissions:
        return
    try:
        allocation.relay_sock.sendto(payload, (peer_ip, peer_port))
    except OSError:
        pass


def handle_relay_packet(relay_sock, payload, peer_addr):
    allocation = relay_sockets.get(relay_sock)
    if allocation is None or peer_addr[0] not in allocation.permissions:
        return
    transaction_id = b"\x00" * 12
    indication = build_response(
        MSG_DATA_INDICATION,
        transaction_id,
        build_xor_addr_attr(ATTR_XOR_PEER_ADDRESS, peer_addr[0], peer_addr[1], transaction_id),
        build_attr(ATTR_DATA, payload),
    )
    try:
        allocation.server_sock.sendto(indication, allocation.client_addr)
    except OSError:
        pass


def handle_udp_packet(sock, data, addr):
    if len(data) < 20:
        return
    message_type, _message_len, magic = struct.unpack_from("!HHI", data)
    if magic != STUN_MAGIC_COOKIE:
        return
    if message_type == MSG_BINDING_REQUEST:
        handle_binding_request(sock, data, addr)
    elif message_type == MSG_ALLOCATE_REQUEST:
        handle_allocate_request(sock, data, addr)
    elif message_type == MSG_REFRESH_REQUEST:
        handle_refresh_request(sock, data, addr)
    elif message_type == MSG_CREATE_PERMISSION_REQUEST:
        handle_create_permission_request(sock, data, addr)
    elif message_type == MSG_SEND_INDICATION:
        handle_send_indication(sock, data, addr)


def run_udp_loop(bind_addresses, port):
    server_sockets = []
    for bind_address in bind_addresses:
        family = socket.AF_INET6 if ":" in bind_address else socket.AF_INET
        sock = socket.socket(family, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if family == socket.AF_INET6:
            sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
        try:
            sock.bind((bind_address, port))
        except OSError as error:
            log("Unable to bind STUN/TURN socket %s:%d: %s" % (bind_address, port, error))
            sock.close()
            continue
        log("STUN/TURN server listening on %s:%d (UDP)" % (bind_address, port))
        server_sockets.append(sock)
    if not server_sockets:
        raise RuntimeError("Unable to bind any STUN/TURN socket")

    while True:
        try:
            readable, _, _ = select.select(server_sockets + list(relay_sockets.keys()), [], [], 1.0)
            for sock in readable:
                data, addr = sock.recvfrom(65535)
                if sock in server_sockets:
                    if sock.family == socket.AF_INET6 and len(addr) == 4:
                        addr = (addr[0], addr[1])
                    handle_udp_packet(sock, data, addr)
                else:
                    handle_relay_packet(sock, data, addr)
            now = time.monotonic()
            for key in [key for key, allocation in allocations.items() if allocation.expired()]:
                delete_allocation(key)
        except KeyboardInterrupt:
            break
        except OSError:
            continue
    for sock in server_sockets:
        sock.close()


def parse_args():
    parser = argparse.ArgumentParser(description="fheroes2 rendezvous, signaling and STUN/TURN server")
    parser.add_argument("--bind", default="0.0.0.0", help="IPv4 or IPv6 address to bind (default: 0.0.0.0)")
    parser.add_argument("--signaling-port", type=int, default=24568, help="TCP signaling port (default: 24568)")
    parser.add_argument("--udp-port", type=int, default=3478, help="UDP STUN/TURN port (default: 3478)")
    parser.add_argument("--username", help="Require this TURN username")
    parser.add_argument("--password", help="TURN password (requires --username)")
    parser.add_argument("--realm", default="fheroes2", help="TURN authentication realm")
    parser.add_argument("--external-address", help="Public address to advertise for TURN relay allocations (for 1:1 NAT hosts)")
    parser.add_argument(
        "--disable-relay",
        "--no-relay",
        dest="disable_relay",
        action="store_true",
        help="Deny TURN relay allocations and allow only direct peer-to-peer ICE connections",
    )
    return parser.parse_args()


def main():
    global turn_hmac_key, turn_realm, turn_username, external_address, relay_mode_disabled
    args = parse_args()
    if (args.username is None) != (args.password is None):
        raise SystemExit("--username and --password must be provided together")

    turn_realm = args.realm
    turn_username = args.username or ""
    external_address = args.external_address
    relay_mode_disabled = args.disable_relay
    if relay_mode_disabled:
        log("TURN relay mode disabled; only direct peer-to-peer ICE connections are allowed")
    if args.username is not None:
        turn_hmac_key = hashlib.md5(("%s:%s:%s" % (args.username, args.realm, args.password)).encode("utf-8")).digest()
        log("TURN authentication enabled for user '%s'" % args.username)

    bind_address = args.bind
    udp_bind_addresses = [bind_address]
    if bind_address == "0.0.0.0":
        udp_bind_addresses = ["0.0.0.0", "::"]
    signaling_server = start_signaling_server(bind_address, args.signaling_port)
    try:
        run_udp_loop(udp_bind_addresses, args.udp_port)
    finally:
        signaling_server.shutdown()
        signaling_server.server_close()


if __name__ == "__main__":
    main()
