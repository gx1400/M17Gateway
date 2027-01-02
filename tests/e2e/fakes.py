# Copyright (C) 2027 by NZ0P
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.

"""Fakes for testing the real M17Gateway binary: a reflector, MMDVMHost, and the frames they swap.

Everything is UDP on 127.0.0.1. No third-party modules.
"""

import os
import select
import signal
import socket
import subprocess
import tempfile
import time

M17_CHARS = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/."


def encode_callsign(callsign):
    """The 6-byte base-40 form, as CM17Utils::encodeCallsign."""
    if callsign == "ALL      ":
        return b"\xff" * 6
    callsign = callsign[:9]
    value = 0
    hashed = callsign.startswith("#")
    body = callsign[1:] if hashed else callsign
    for c in reversed(body):
        pos = M17_CHARS.find(c)
        value = value * 40 + (pos if pos >= 0 else 0)
    if hashed:
        value += 262144000000000
    return value.to_bytes(6, "big")


def decode_callsign(data):
    value = int.from_bytes(data[:6], "big")
    if value == 0xFFFFFFFFFFFF:
        return "ALL      "
    out = ""
    if value >= 262144000000000:
        out = "#"
        value -= 262144000000000
    while value > 0:
        out += M17_CHARS[value % 40]
        value //= 40
    return out


def crc16(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x5935) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


# Network stream frame (54 bytes): "M17 ", stream ID (2), LSF without its CRC (28: DST 6,
# SRC 6, TYPE 2, META 14), frame number (2), payload (16), CRC (2) over the first 52 bytes
VOICE_TYPE = bytes([0x00, 0x05])  # stream, voice, no encryption, CAN 0


def stream_frame(src, dst, fn, last=False, stream_id=0x1234, payload=None, crc=True):
    frame = bytearray(b"M17 ")
    frame += stream_id.to_bytes(2, "big")
    frame += encode_callsign(dst) + encode_callsign(src) + VOICE_TYPE + bytes(14)
    frame += (fn | (0x8000 if last else 0)).to_bytes(2, "big")
    frame += payload if payload is not None else bytes([fn & 0xFF]) * 16
    frame += crc16(frame).to_bytes(2, "big") if crc else bytes(2)
    return bytes(frame)


def meta_text(frames):
    """The text sent in the META field of a voice stream's frames. The text comes in up to four
    13-byte chunks that take turns; the first META byte's low four bits say which chunk it is."""
    chunks = {}
    for f in frames:
        control = f[20] & 0x0F
        if control:
            index = (control & -control).bit_length() - 1
            chunks.setdefault(index, f[21:34])
    return b"".join(chunks[i] for i in sorted(chunks)).decode("ascii", "replace")


def frame_fields(frame):
    return {
        "magic": frame[0:4],
        "stream_id": int.from_bytes(frame[4:6], "big"),
        "dst": decode_callsign(frame[6:12]),
        "src": decode_callsign(frame[12:18]),
        "fn": int.from_bytes(frame[34:36], "big"),
        "payload": frame[36:52],
        "crc_ok": crc16(frame[:52]) == int.from_bytes(frame[52:54], "big"),
    }


# Packet (M17P): "M17P", LSF with its CRC (30), then the packet data ending in its own CRC
PACKET_TYPE = bytes([0x00, 0x02])  # packet, data


def packet(src, dst, text, can=0):
    # The channel access number is bits 7 to 10 of TYPE
    kind = (int.from_bytes(PACKET_TYPE, "big") | (can << 7)).to_bytes(2, "big")
    lsf = bytearray(encode_callsign(dst) + encode_callsign(src) + kind + bytes(14))
    lsf += crc16(lsf).to_bytes(2, "big")
    data = bytearray(b"\x05" + text.encode() + b"\x00")  # SMS
    data += crc16(data).to_bytes(2, "big")
    return b"M17P" + bytes(lsf) + bytes(data)


def packet_text(data):
    """The sender, destination, channel access number and SMS text of an M17P packet, with whether
    both CRCs are right."""
    lsf = data[4:34]
    payload = data[34:]
    body, crc = payload[:-2], payload[-2:]
    ok = crc16(lsf[:28]) == int.from_bytes(lsf[28:30], "big") and crc16(body) == int.from_bytes(crc, "big")
    text = body[1:].split(b"\x00")[0].decode("ascii", "replace") if body[:1] == b"\x05" else None
    can = (int.from_bytes(lsf[12:14], "big") >> 7) & 0x0F
    return {"dst": decode_callsign(lsf[0:6]), "src": decode_callsign(lsf[6:12]), "text": text, "crc_ok": ok, "can": can}


def free_ports(n):
    """n different free UDP ports. The sockets stay open until all are chosen, so the system
    can't hand out the same port twice."""
    socks = []
    try:
        for _ in range(n):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.bind(("127.0.0.1", 0))
            socks.append(s)
        return [s.getsockname()[1] for s in socks]
    finally:
        for s in socks:
            s.close()


class Endpoint:
    """A UDP socket on 127.0.0.1 that records what it receives."""

    def __init__(self, port=0):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", port))
        self.port = self.sock.getsockname()[1]
        self.peer = None

    def close(self):
        self.sock.close()

    def send(self, data, addr=None):
        self.sock.sendto(data, addr or self.peer)

    def recv(self, timeout=2.0):
        """The next datagram, or None."""
        ready, _, _ = select.select([self.sock], [], [], timeout)
        if not ready:
            return None
        data, self.peer = self.sock.recvfrom(2048)
        return data

    def recv_until(self, predicate, timeout=5.0):
        """The first datagram matching predicate within the time, skipping others, or None."""
        end = time.monotonic() + timeout
        while True:
            left = end - time.monotonic()
            if left <= 0:
                return None
            data = self.recv(left)
            if data is not None and predicate(data):
                return data

    def collect(self, duration, predicate=lambda d: True):
        """Every matching datagram received for the time."""
        out = []
        end = time.monotonic() + duration
        while True:
            left = end - time.monotonic()
            if left <= 0:
                return out
            data = self.recv(left)
            if data is not None and predicate(data):
                out.append(data)


class FakeReflector(Endpoint):
    """Answers nothing on its own; tests decide what it says."""

    def control(self, magic):
        return magic.encode() + encode_callsign("M17-M17")

    def wait_conn(self, timeout=5.0):
        return self.recv_until(lambda d: d[:4] == b"CONN", timeout)

    def accept(self, timeout=5.0):
        """Wait for a CONN and ACKN it; the CONN, or None."""
        conn = self.wait_conn(timeout)
        if conn is not None:
            self.send(b"ACKN")
        return conn

    def answer_probe(self, timeout=3.0):
        """Answer the gateway's PARROT probe as a current reflector does, by sending it back."""
        probe = self.recv_until(lambda d: d[:4] == b"M17P" and decode_callsign(d[4:10]) == "PARROT", timeout)
        if probe is not None:
            self.send(probe)
        return probe


class FakeMMDVM(Endpoint):
    """MMDVMHost's end of the local link: the gateway sends to it, and only accepts from it."""

    def __init__(self, gateway_port, port=0):
        super().__init__(port)
        self.gateway = ("127.0.0.1", gateway_port)

    def transmit(self, src, dst, frames=5, stream_id=0x1234, interval=0.04):
        """A short RF transmission, as MMDVMHost passes it on (CRC zero, as MMDVMHost sends it)."""
        for fn in range(frames):
            self.send(stream_frame(src, dst, fn, last=(fn == frames - 1), stream_id=stream_id, crc=False), self.gateway)
            time.sleep(interval)

    def send_packet(self, data):
        self.send(data, self.gateway)


class Gateway:
    """The real binary with a generated configuration. Use as a context manager."""

    def __init__(self, binary, hosts, startup="", remote=True, voice=False, audio_dir="", extra=None,
                 hosts2=None, revert=False, hang_time=240):
        self.binary = binary
        self.dir = tempfile.mkdtemp(prefix="m17gw-e2e-")
        self.gateway_port, self.rpt_port, self.network_port, self.remote_port = free_ports(4)
        self.log_path = os.path.join(self.dir, "stdout.log")

        hosts_file = os.path.join(self.dir, "M17Hosts.txt")
        with open(hosts_file, "w") as f:
            for name, port in hosts.items():
                f.write(f"{name} 127.0.0.1 {port}\n")
        hosts2_file = os.path.join(self.dir, "private.txt")
        with open(hosts2_file, "w") as f:
            for name, port in (hosts2 or {}).items():
                f.write(f"{name} 127.0.0.1 {port}\n")

        sections = {
            "General": {"Callsign": "N1ADJ", "Suffix": "H", "RptAddress": "127.0.0.1",
                        "RptPort": self.rpt_port, "LocalPort": self.gateway_port, "Debug": 0, "Daemon": 0},
            "Info": {"RXFrequency": 435000000, "TXFrequency": 435000000, "Power": 1, "Latitude": 0.0,
                     "Longitude": 0.0, "Height": 0, "Name": "Test", "Description": "e2e"},
            "Log": {"DisplayLevel": 1, "FileLevel": 0, "FilePath": self.dir, "FileRoot": "M17Gateway", "FileRotate": 0},
            "Voice": {"Enabled": 1 if voice else 0, "Language": "en_GB", "Directory": audio_dir},
            "APRS": {"Enable": 0},
            "Network": {"Port": self.network_port, "HostsFile1": hosts_file, "HostsFile2": hosts2_file,
                        "ReloadTime": 0, "Revert": 1 if revert else 0, "HangTime": hang_time, "Debug": 0},
            "Remote Commands": {"Enable": 1 if remote else 0, "Port": self.remote_port},
        }
        if startup:
            sections["Network"]["Startup"] = startup
        for section, keys in (extra or {}).items():
            sections.setdefault(section, {}).update(keys)

        self.ini = os.path.join(self.dir, "M17Gateway.ini")
        with open(self.ini, "w") as f:
            for section, keys in sections.items():
                f.write(f"[{section}]\n")
                for k, v in keys.items():
                    f.write(f"{k}={v}\n")
                f.write("\n")

        self.mmdvm = FakeMMDVM(self.gateway_port, self.rpt_port)
        self.proc = None

    def __enter__(self):
        self.log = open(self.log_path, "w")
        # E2E_EXEC runs the binary through another command, such as qemu-arm for a cross-compiled build
        wrapper = os.environ.get("E2E_EXEC", "").split()
        self.proc = subprocess.Popen(wrapper + [self.binary, self.ini], stdout=self.log, stderr=subprocess.STDOUT)
        time.sleep(0.3)
        return self

    def __exit__(self, *exc):
        self.stop()
        self.mmdvm.close()
        return False

    def stop(self, sig=signal.SIGTERM, timeout=5.0):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.send_signal(sig)
            try:
                self.proc.wait(timeout)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        if not self.log.closed:
            self.log.close()

    def output(self):
        with open(self.log_path) as f:
            return f.read()

    def command(self, text, reply=True, timeout=2.0):
        """A remote command over UDP; its answer, or None."""
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.sendto(text.encode(), ("127.0.0.1", self.remote_port))
            if not reply:
                return None
            ready, _, _ = select.select([s], [], [], timeout)
            if not ready:
                return None
            return s.recv(1024).decode()
        finally:
            s.close()
