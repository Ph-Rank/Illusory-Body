"""Fixed GameStream channel framing for the restricted Windows guest lab."""

import hashlib
import hmac
import select
import secrets
import socket
import struct


HOST = "127.0.0.1"
GUEST = "10.0.2.15"
BASE_PORT = 57889
TCP_HOP = 57930
UDP_CHANNELS = ((1, "video", 57898), (2, "control", 57899), (3, "audio", 57900))
MAX_PACKET = 2048
HELLO = struct.Struct("!4sB16s")
LENGTH = struct.Struct("!H")
MAGIC = b"VNGR"
TAG_LENGTH = hashlib.sha256().digest_size


def read_bytes(connection, length):
    result = bytearray()
    while len(result) < length:
        block = connection.recv(length - len(result))
        if not block:
            raise EOFError("lab TCP hop closed")
        result.extend(block)
    return bytes(result)


def tag(key, label, hello):
    return hmac.digest(key, label + hello, "sha256")


def authenticate_host(connection, key, channel):
    hello = HELLO.pack(MAGIC, channel, secrets.token_bytes(16))
    connection.sendall(hello + tag(key, b"host", hello))
    reply = read_bytes(connection, TAG_LENGTH)
    if not hmac.compare_digest(reply, tag(key, b"guest", hello)):
        raise ValueError("guest relay did not authenticate the fixed channel")


def authenticate_guest(connection, key, accepted):
    hello = read_bytes(connection, HELLO.size)
    signature = read_bytes(connection, TAG_LENGTH)
    magic, channel, _ = HELLO.unpack(hello)
    if (magic != MAGIC or channel not in accepted
            or not hmac.compare_digest(signature, tag(key, b"host", hello))):
        raise ValueError("refused unowned relay channel")
    connection.sendall(tag(key, b"guest", hello))
    return channel


def checked_packet(packet):
    if not 1 <= len(packet) <= MAX_PACKET:
        raise ValueError("datagram outside the bounded GameStream frame size")
    return packet


def send_frame(connection, packet):
    connection.sendall(LENGTH.pack(len(checked_packet(packet))) + packet)


def read_frame(connection):
    length, = LENGTH.unpack(read_bytes(connection, LENGTH.size))
    if not 1 <= length <= MAX_PACKET:
        raise ValueError("invalid lab TCP datagram length")
    return read_bytes(connection, length)


def bind_windows_udp(port):
    endpoint = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        endpoint.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        endpoint.bind((HOST, port))
    except OSError:
        endpoint.close()
        raise
    return endpoint


def host_pump(peer_socket, connection, owns_peer, stop, stats):
    pinned_peer = None
    while not stop.is_set():
        ready, _, _ = select.select((peer_socket, connection), (), (), 0.25)
        for handle in ready:
            if handle == connection:
                packet = read_frame(connection)
                stats["read_from_tcp"] += 1
                if pinned_peer is not None and owns_peer(pinned_peer):
                    peer_socket.sendto(packet, pinned_peer)
                    stats["toward_receiver"] += 1
                continue
            try:
                packet, sender = peer_socket.recvfrom(MAX_PACKET + 1)
            except ConnectionResetError as error:
                if getattr(error, "winerror", None) != 10054:
                    raise
                stats["udp_peer_reset"] += 1
                continue
            stats["read_from_udp"] += 1
            if sender[0] != HOST or (pinned_peer and sender != pinned_peer) or not owns_peer(sender):
                stats["rejected_unowned_sender"] += 1
                continue
            pinned_peer = sender
            send_frame(connection, packet)
            stats["toward_guest"] += 1


def guest_pump(peer_socket, connection, stop, stats):
    while not stop.is_set():
        ready, _, _ = select.select((peer_socket, connection), (), (), 0.25)
        for handle in ready:
            if handle == connection:
                packet = read_frame(connection)
                try:
                    peer_socket.send(packet)
                except ConnectionRefusedError:
                    stats["udp_peer_refused"] += 1
                    continue
                stats["toward_sunshine"] += 1
            else:
                try:
                    packet = peer_socket.recv(MAX_PACKET + 1)
                except ConnectionRefusedError:
                    # A fixed UDP port can open after the client's first ping.
                    # Report that loss and keep the authenticated TCP connection.
                    stats["udp_peer_refused"] += 1
                    continue
                send_frame(connection, packet)
                stats["toward_windows"] += 1


def host_channel(channel, port, key, owns_peer, stop, started, stats):
    if not any(channel == expected and port == number for expected, _, number in UDP_CHANNELS):
        raise ValueError("unknown lab GameStream channel")
    with bind_windows_udp(port) as datagrams:
        with socket.create_connection((HOST, TCP_HOP), timeout=4, source_address=(HOST, 0)) as tunnel:
            tunnel.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            authenticate_host(tunnel, key, channel)
            started.set()
            host_pump(datagrams, tunnel, owns_peer, stop, stats)


def guest_channel(channel, connection, stop, stats):
    port = next(port for index, _, port in UDP_CHANNELS if index == channel)
    with connection, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as datagrams:
        datagrams.bind((GUEST, 0))
        datagrams.connect((GUEST, port))
        guest_pump(datagrams, connection, stop, stats)
