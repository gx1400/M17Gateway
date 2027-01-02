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

"""Black-box tests of the real M17Gateway binary against a fake reflector and a fake MMDVMHost.

They pin what the gateway does today, so a later change shows which behaviour it touches.

    python3 tests/e2e/run.py ./M17Gateway [unittest arguments, e.g. -k echo]
"""

import json
import os
import re
import shutil
import signal
import socket
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from fakes import (Broker, Endpoint, FakeReflector, Gateway, MqttClient, decode_callsign, encode_callsign,  # noqa: E402
                   find_broker, frame_fields, meta_text, packet, packet_text, stream_frame)

BINARY = None
SOURCE_DIR = None

LINK_CALLSIGN = "N1ADJ   H"


def is_stream(d):
    return d[:4] == b"M17 "


def is_packet(d):
    return d[:4] == b"M17P"


def is_user_packet(d):
    """An M17P that isn't the gateway's PARROT probe."""
    return is_packet(d) and decode_callsign(d[4:10]) != "PARROT"


class GatewayTest(unittest.TestCase):
    def setUp(self):
        self.refl = FakeReflector()
        self.refl2 = FakeReflector()
        self.gateways = []

    def failed(self):
        result = getattr(self._outcome, "result", None)
        if result is None:
            return False
        return any(test is self for test, _ in result.failures + result.errors)

    def tearDown(self):
        # Runs after the test's own outcome is recorded, so the gateway's output can go with a failure
        self.addCleanup(self.dump_logs)
        for gw in self.gateways:
            gw.stop()

    def dump_logs(self):
        failed = self.failed()
        for gw in self.gateways:
            gw.stop()
            gw.mmdvm.close()
            if failed or os.environ.get("E2E_SHOW_LOG"):
                sys.stderr.write(f"\n--- gateway output ({self.id()}) ---\n{gw.output()}\n")
        self.refl.close()
        self.refl2.close()

    def gateway(self, **kw):
        kw.setdefault("hosts", {"M17-M17": self.refl.port, "M17-TWO": self.refl2.port})
        gw = Gateway(BINARY, **kw)
        self.gateways.append(gw)
        return gw.__enter__()

    def linked_gateway(self, **kw):
        """A gateway linked at startup to M17-M17 C, with the PARROT probe answered (a current reflector)."""
        gw = self.gateway(startup="M17-M17_C", **kw)
        self.assertIsNotNone(self.refl.accept(), "no CONN at startup")
        self.assertIsNotNone(self.refl.answer_probe(), "no PARROT probe after linking")
        return gw


class StartupTest(GatewayTest):
    def test_links_to_the_startup_reflector(self):
        self.gateway(startup="M17-M17_C")
        conn = self.refl.wait_conn()
        self.assertIsNotNone(conn)
        self.assertEqual(len(conn), 11)
        self.assertEqual(decode_callsign(conn[4:10]), LINK_CALLSIGN)
        self.assertEqual(conn[10:11], b"C")

    def test_status_and_host_when_linked(self):
        gw = self.linked_gateway()
        self.assertEqual(gw.command("status"), "m17:conn")
        self.assertEqual(gw.command("host"), 'm17:"M17-M17_C"')

    def test_status_and_host_without_a_reflector(self):
        gw = self.gateway()
        self.assertEqual(gw.command("status"), "m17:disc")
        self.assertEqual(gw.command("host"), 'm17:"NONE"')
        self.assertIsNone(self.refl.recv(0.5))

    # An unknown startup reflector is logged, and the gateway runs unlinked, as before
    def test_unknown_startup_reflector_runs_unlinked(self):
        gw = self.gateway(startup="M17-XXX_C")
        self.assertIsNone(self.refl.recv(1.0))
        self.assertEqual(gw.command("status"), "m17:disc")
        self.assertEqual(gw.command("host"), 'm17:"NONE"')
        self.assertIsNone(gw.proc.poll(), "the gateway exited")
        gw.stop()
        self.assertIn("M17-XXX C isn't in the hosts files", gw.output())

    def test_startup_reflector_without_a_module_is_logged(self):
        gw = self.gateway(startup="M17-M17_1")
        self.assertIsNone(self.refl.recv(1.0))
        self.assertEqual(gw.command("status"), "m17:disc")
        gw.stop()
        self.assertIn("has no module", gw.output())

    def test_conn_is_resent_until_answered(self):
        self.gateway(startup="M17-M17_C")
        self.assertIsNotNone(self.refl.wait_conn())
        start = time.monotonic()
        self.assertIsNotNone(self.refl.wait_conn(timeout=5.0))
        self.assertGreater(time.monotonic() - start, 2.0)

    def test_nack_stops_the_link(self):
        gw = self.gateway(startup="M17-M17_C")
        self.assertIsNotNone(self.refl.wait_conn())
        self.refl.send(b"NACK")
        self.assertIsNone(self.refl.recv_until(lambda d: d[:4] == b"CONN", timeout=4.0))
        self.assertEqual(gw.command("status"), "m17:disc")

    # A reflector whose ACKN is lost on the way, but which PINGs the client it has added
    def test_lost_ackn_is_recovered_by_a_ping(self):
        gw = self.gateway(startup="M17-M17_C")
        self.assertIsNotNone(self.refl.wait_conn())
        self.refl.send(self.refl.control("PING"))
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"PONG"))
        time.sleep(0.3)
        self.assertEqual(gw.command("status"), "m17:conn")
        self.assertIsNone(self.refl.recv_until(lambda d: d[:4] == b"CONN", timeout=3.5), "CONN sent again")
        gw.stop()
        self.assertIn("ACKN was lost", gw.output())

    def test_ping_gets_pong(self):
        self.linked_gateway()
        self.refl.send(self.refl.control("PING"))
        pong = self.refl.recv_until(lambda d: d[:4] == b"PONG")
        self.assertIsNotNone(pong)
        self.assertEqual(decode_callsign(pong[4:10]), LINK_CALLSIGN)

    # Unchanged by default: a DISC from the reflector leaves the gateway unlinked
    def test_disc_from_reflector_stays_unlinked_by_default(self):
        gw = self.linked_gateway()
        self.refl.send(b"DISC")
        self.assertIsNone(self.refl.recv_until(lambda d: d[:4] == b"CONN", timeout=4.0))
        self.assertEqual(gw.command("status"), "m17:disc")

    def test_relink_after_disc(self):
        gw = self.linked_gateway(extra={"Network": {"RelinkAfterDisc": 2}})
        self.refl.send(b"DISC")
        start = time.monotonic()
        conn = self.refl.wait_conn(timeout=5.0)
        self.assertIsNotNone(conn, "no CONN after the DISC")
        self.assertGreater(time.monotonic() - start, 1.5)
        self.assertEqual(conn[10:11], b"C")
        self.refl.send(b"ACKN")
        time.sleep(0.3)
        self.assertEqual(gw.command("status"), "m17:conn")

    def test_no_relink_after_disc_if_the_link_was_dropped(self):
        gw = self.linked_gateway(extra={"Network": {"RelinkAfterDisc": 2}})
        self.refl.send(b"DISC")
        time.sleep(0.5)
        gw.command("Reflector", reply=False)
        self.assertIsNone(self.refl.recv_until(lambda d: d[:4] == b"CONN", timeout=3.5))

    def test_no_relink_after_disc_if_linked_elsewhere(self):
        gw = self.linked_gateway(extra={"Network": {"RelinkAfterDisc": 2}})
        self.refl.send(b"DISC")
        time.sleep(0.5)
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNone(self.refl.recv_until(lambda d: d[:4] == b"CONN", timeout=3.5))

    # UNLINK from a radio during the wait means stay unlinked
    def test_no_relink_after_disc_if_a_radio_sends_unlink(self):
        gw = self.linked_gateway(extra={"Network": {"RelinkAfterDisc": 2}})
        self.refl.send(b"DISC")
        time.sleep(0.5)
        gw.mmdvm.transmit("N1ADJ", "UNLINK", frames=3, stream_id=0x5555)
        self.assertIsNone(self.refl.recv_until(lambda d: d[:4] == b"CONN", timeout=3.5))

    # The wait ending while the echo is in use only delays the link
    def test_relink_after_disc_waits_for_the_echo(self):
        gw = self.linked_gateway(extra={"Network": {"RelinkAfterDisc": 2}})
        self.refl.send(b"DISC")
        time.sleep(1.2)
        # Two seconds to ECHO, which are then played back: the wait ends in the middle
        gw.mmdvm.transmit("N1ADJ", "ECHO", frames=50, stream_id=0x4444)
        conn = self.refl.wait_conn(timeout=12.0)
        self.assertIsNotNone(conn, "no CONN once the echo had finished")
        self.assertEqual(conn[10:11], b"C")

    def test_stop_sends_disc(self):
        gw = self.linked_gateway()
        gw.stop()
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"DISC", timeout=3.0))

    def test_pings_mmdvm(self):
        gw = self.gateway()
        self.assertIsNotNone(gw.mmdvm.recv_until(lambda d: d[:4] == b"PING", timeout=7.0))


def udp_listen_addresses(port):
    """The local addresses of UDP sockets bound to the port, from /proc/net/udp and udp6."""
    found = set()
    for name, width in (("/proc/net/udp", 8), ("/proc/net/udp6", 32)):
        try:
            with open(name) as f:
                next(f)
                for line in f:
                    local = line.split()[1]
                    addr, p = local.split(":")
                    if int(p, 16) == port:
                        found.add(addr if width == 32 else socket.inet_ntoa(bytes.fromhex(addr)[::-1]))
        except FileNotFoundError:
            pass
    return found


class ListenAddressTest(GatewayTest):
    """[General] LocalAddress and [Remote Commands] Address: unset, every interface as before."""

    def test_default_is_every_interface(self):
        gw = self.gateway()
        self.assertEqual(udp_listen_addresses(gw.remote_port), {"0.0.0.0"})
        self.assertEqual(udp_listen_addresses(gw.gateway_port), {"0.0.0.0"})

    def test_remote_commands_on_loopback(self):
        gw = self.gateway(extra={"Remote Commands": {"Address": "127.0.0.1"}})
        self.assertEqual(udp_listen_addresses(gw.remote_port), {"127.0.0.1"})
        self.assertEqual(gw.command("status"), "m17:disc")

    def test_mmdvm_port_on_loopback(self):
        gw = self.linked_gateway(extra={"General": {"LocalAddress": "127.0.0.1"}})
        self.assertEqual(udp_listen_addresses(gw.gateway_port), {"127.0.0.1"})
        gw.mmdvm.transmit("N1ADJ", "ALL      ", frames=2)
        self.assertEqual(len(self.refl.collect(1.0, is_stream)), 2)

    def test_bad_remote_address_leaves_the_gateway_running(self):
        gw = self.gateway(extra={"Remote Commands": {"Address": "192.0.2.1"}})
        self.assertIsNone(gw.command("status", timeout=0.5))
        self.assertIsNone(gw.proc.poll(), "the gateway exited")
        self.assertIn("Cannot bind", gw.output())


class RemoteCommandTest(GatewayTest):
    def test_reflector_command_links(self):
        gw = self.gateway()
        gw.command("Reflector M17-TWO A", reply=False)
        conn = self.refl2.wait_conn()
        self.assertIsNotNone(conn)
        self.assertEqual(conn[10:11], b"A")
        self.refl2.send(b"ACKN")
        time.sleep(0.3)
        self.assertEqual(gw.command("status"), "m17:conn")
        self.assertEqual(gw.command("host"), 'm17:"M17-TWO_A"')

    def test_reflector_command_underscore_form(self):
        gw = self.gateway()
        gw.command("Reflector M17-TWO_B", reply=False)
        conn = self.refl2.wait_conn()
        self.assertIsNotNone(conn)
        self.assertEqual(conn[10:11], b"B")

    def test_reflector_command_switches(self):
        gw = self.linked_gateway()
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"DISC"))
        self.assertIsNotNone(self.refl2.wait_conn())

    def test_empty_reflector_command_unlinks(self):
        gw = self.linked_gateway()
        gw.command("Reflector", reply=False)
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"DISC"))
        self.refl.send(b"DISC")
        time.sleep(0.3)
        self.assertEqual(gw.command("status"), "m17:disc")
        self.assertEqual(gw.command("host"), 'm17:"NONE"')

    # An unknown reflector drops the current link (M17Gateway's behaviour, which m17-gateway copies)
    def test_unknown_reflector_drops_the_link(self):
        gw = self.linked_gateway()
        gw.command("Reflector M17-XXX C", reply=False)
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"DISC"))
        self.assertEqual(gw.command("host"), 'm17:"NONE"')

    def test_relink_to_the_reflector_just_left(self):
        gw = self.linked_gateway()
        gw.command("Reflector", reply=False)
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"DISC"))
        self.refl.send(b"DISC")
        time.sleep(0.3)
        gw.command("Reflector M17-M17 C", reply=False)
        self.assertIsNotNone(self.refl.wait_conn())

    def test_unknown_command_gets_no_answer(self):
        gw = self.gateway()
        self.assertIsNone(gw.command("bogus", timeout=0.5))
        self.assertIsNone(gw.proc.poll())

    # A datagram longer than the command buffer is cut short, not written past its end
    def test_long_datagram_is_safe(self):
        gw = self.linked_gateway()
        for size in (99, 100, 101, 200, 250, 1400):
            gw.command("X" * size, reply=False)
        time.sleep(0.3)
        self.assertIsNone(gw.proc.poll(), "the gateway exited")
        self.assertEqual(gw.command("status"), "m17:conn")

    def test_remote_commands_off(self):
        gw = self.gateway(remote=False)
        self.assertIsNone(gw.command("status", timeout=0.5))


class WaitForClearTest(GatewayTest):
    """[Remote Commands] WaitForClear=1 holds a link change while the channel is busy."""

    def stream_from_reflector(self, seconds, stream_id=0x3333):
        """Voice from the reflector for the time, in a background thread; the thread."""
        def run():
            frames = int(seconds / 0.04)
            for fn in range(frames):
                self.refl.send(stream_frame("G4KLX", "M17-M17 C", fn, last=(fn == frames - 1), stream_id=stream_id))
                time.sleep(0.04)
        t = threading.Thread(target=run)
        t.start()
        return t

    def test_default_acts_at_once(self):
        gw = self.linked_gateway()
        t = self.stream_from_reflector(3.0)
        time.sleep(0.5)
        start = time.monotonic()
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.wait_conn(timeout=2.0))
        self.assertLess(time.monotonic() - start, 1.0)
        t.join()

    def test_held_while_a_stream_is_relayed(self):
        gw = self.linked_gateway(extra={"Remote Commands": {"WaitForClear": 1}})
        t = self.stream_from_reflector(3.0)
        time.sleep(0.5)
        gw.command("Reflector M17-TWO A", reply=False)
        # status and host still answer at once, and the link hasn't changed yet
        self.assertEqual(gw.command("host"), 'm17:"M17-M17_C"')
        self.assertIsNone(self.refl2.wait_conn(timeout=2.0), "linked during the stream")
        t.join()
        end = time.monotonic()
        self.assertIsNotNone(self.refl2.wait_conn(timeout=4.0), "not linked after the stream")
        self.assertLess(time.monotonic() - end, 3.5)

    def test_held_while_a_local_radio_transmits(self):
        gw = self.linked_gateway(extra={"Remote Commands": {"WaitForClear": 1}})
        def rf():
            gw.mmdvm.transmit("N1ADJ", "ALL      ", frames=60)
        t = threading.Thread(target=rf)
        t.start()
        time.sleep(0.5)
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNone(self.refl2.wait_conn(timeout=1.5), "linked while the radio was transmitting")
        t.join()
        self.assertIsNotNone(self.refl2.wait_conn(timeout=4.0))

    def test_the_latest_held_command_wins(self):
        gw = self.linked_gateway(extra={"Remote Commands": {"WaitForClear": 1}})
        t = self.stream_from_reflector(2.5)
        time.sleep(0.5)
        gw.command("Reflector M17-TWO A", reply=False)
        time.sleep(0.2)
        gw.command("Reflector M17-TWO B", reply=False)
        t.join()
        conn = self.refl2.wait_conn(timeout=4.0)
        self.assertIsNotNone(conn)
        self.assertEqual(conn[10:11], b"B")
        self.assertIsNone(self.refl2.recv_until(lambda d: d[:4] == b"CONN" and d[10:11] == b"A", timeout=1.0))

    def test_acts_at_once_when_the_channel_is_clear(self):
        gw = self.linked_gateway(extra={"Remote Commands": {"WaitForClear": 1}})
        time.sleep(1.2)
        start = time.monotonic()
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.wait_conn(timeout=2.0))
        self.assertLess(time.monotonic() - start, 1.0)


class StreamTest(GatewayTest):
    def test_rf_voice_goes_to_the_reflector(self):
        gw = self.linked_gateway()
        gw.mmdvm.transmit("N1ADJ", "ALL      ", frames=3)
        frames = self.refl.collect(1.0, is_stream)
        self.assertEqual(len(frames), 3)
        for i, f in enumerate(frames):
            fields = frame_fields(f)
            self.assertEqual(fields["src"], "N1ADJ")
            self.assertEqual(fields["dst"], "ALL      ")
            self.assertEqual(fields["fn"] & 0x7FFF, i)
            # MMDVMHost sends a zero CRC; the gateway fills it in
            self.assertTrue(fields["crc_ok"], f"frame {i} has a bad CRC")
        self.assertTrue(frame_fields(frames[-1])["fn"] & 0x8000)

    def test_rf_voice_to_a_callsign_goes_unchanged(self):
        gw = self.linked_gateway()
        gw.mmdvm.transmit("N1ADJ", "NZ0P", frames=2)
        frames = self.refl.collect(1.0, is_stream)
        self.assertEqual(len(frames), 2)
        self.assertEqual(frame_fields(frames[0])["dst"], "NZ0P")

    # A reflector that doesn't answer the PARROT probe is a legacy one: broadcasts are
    # readdressed to the reflector and module
    def test_legacy_reflector_gets_the_reflector_as_destination(self):
        gw = self.gateway(startup="M17-M17_C")
        self.assertIsNotNone(self.refl.accept())
        probes = self.refl.collect(5.5, is_packet)
        self.assertEqual(len(probes), 3, "three PARROT probes")
        gw.mmdvm.transmit("N1ADJ", "ALL      ", frames=2)
        frames = self.refl.collect(1.0, is_stream)
        self.assertEqual(len(frames), 2)
        self.assertEqual(frame_fields(frames[0])["dst"], "M17-M17 C")
        self.assertTrue(frame_fields(frames[0])["crc_ok"])

    def test_no_voice_to_the_reflector_when_unlinked(self):
        gw = self.gateway()
        gw.mmdvm.transmit("N1ADJ", "ALL      ", frames=2)
        self.assertEqual(self.refl.collect(0.5, is_stream), [])

    # Current behaviour: the destination is rewritten with setDest("ALL"), which encodes the
    # three letters ALL in base 40, not the broadcast address 0xFFFFFFFFFFFF
    def test_reflector_voice_goes_to_rf_addressed_to_all(self):
        gw = self.linked_gateway()
        for fn in range(3):
            self.refl.send(stream_frame("G4KLX", "M17-M17 C", fn, last=(fn == 2)))
            time.sleep(0.04)
        frames = gw.mmdvm.collect(1.0, is_stream)
        self.assertEqual(len(frames), 3)
        self.assertEqual(frame_fields(frames[0])["src"], "G4KLX")
        self.assertEqual(frames[0][6:12], encode_callsign("ALL"))

    def test_rf_drop_is_not_forwarded(self):
        gw = self.linked_gateway(extra={"General": {"RFDrop": "CTRL"}})
        gw.mmdvm.transmit("N1ADJ", "CTRL", frames=2)
        self.assertEqual(self.refl.collect(0.6, is_stream), [])
        self.assertEqual(gw.mmdvm.collect(0.2, is_stream), [])


class EchoTest(GatewayTest):
    def test_echo_plays_back_locally(self):
        gw = self.linked_gateway()
        gw.mmdvm.transmit("N1ADJ", "ECHO", frames=5)
        frames = gw.mmdvm.collect(4.0, is_stream)
        self.assertEqual(len(frames), 5)
        self.assertEqual([frame_fields(f)["payload"] for f in frames],
                         [bytes([fn]) * 16 for fn in range(5)])
        # Not sent to the reflector
        self.assertEqual(self.refl.collect(0.2, is_stream), [])

    def test_echo_works_without_a_reflector(self):
        gw = self.gateway()
        gw.mmdvm.transmit("N1ADJ", "ECHO", frames=3)
        self.assertEqual(len(gw.mmdvm.collect(4.0, is_stream)), 3)

    def test_echo_packet_comes_back(self):
        gw = self.linked_gateway()
        sent = packet("N1ADJ", "ECHO", "hello")
        gw.mmdvm.send_packet(sent)
        back = gw.mmdvm.recv_until(is_packet, timeout=3.0)
        self.assertEqual(back, sent)
        self.assertEqual(self.refl.collect(0.2, is_user_packet), [])

    # By default only the bare forms are commands; the prefixed ones go to the reflector
    def test_hash_echo_is_forwarded(self):
        gw = self.linked_gateway()
        gw.mmdvm.transmit("N1ADJ", "#ECHO", frames=2)
        self.assertEqual(len(self.refl.collect(1.0, is_stream)), 2)


    def test_prefixed_echo_when_enabled(self):
        gw = self.linked_gateway(extra={"General": {"PrefixedCommands": 1}})
        for dst in ("/ECHO", "#ECHO"):
            gw.mmdvm.transmit("N1ADJ", dst, frames=3, stream_id=0x2000 + len(dst))
            self.assertEqual(len(gw.mmdvm.collect(4.0, is_stream)), 3, f"{dst} not echoed")
            self.assertEqual(self.refl.collect(0.2, is_stream), [], f"{dst} reached the reflector")

    def test_bare_echo_still_works_with_prefixes(self):
        gw = self.gateway(extra={"General": {"PrefixedCommands": 1}})
        gw.mmdvm.transmit("N1ADJ", "ECHO", frames=3)
        self.assertEqual(len(gw.mmdvm.collect(4.0, is_stream)), 3)

    def test_prefixed_echo_packet_when_enabled(self):
        gw = self.linked_gateway(extra={"General": {"PrefixedCommands": 1}})
        sent = packet("N1ADJ", "#ECHO", "hello")
        gw.mmdvm.send_packet(sent)
        self.assertEqual(gw.mmdvm.recv_until(is_packet, timeout=3.0), sent)
        self.assertEqual(self.refl.collect(0.2, is_user_packet), [])

    def test_other_hash_destinations_still_forwarded(self):
        gw = self.linked_gateway(extra={"General": {"PrefixedCommands": 1}})
        gw.mmdvm.transmit("N1ADJ", "#ECHOX", frames=2)
        self.assertEqual(len(self.refl.collect(1.0, is_stream)), 2)


class PacketTest(GatewayTest):
    def test_rf_packet_goes_to_the_reflector(self):
        gw = self.linked_gateway()
        sent = packet("N1ADJ", "NZ0P", "hi")
        gw.mmdvm.send_packet(sent)
        self.assertEqual(self.refl.recv_until(is_user_packet), sent)

    def test_reflector_packet_goes_to_rf(self):
        gw = self.linked_gateway()
        sent = packet("G4KLX", "N1ADJ", "hi")
        self.refl.send(sent)
        got = gw.mmdvm.recv_until(is_packet)
        self.assertIsNotNone(got)
        self.assertEqual(decode_callsign(got[4:10]), "N1ADJ")
        self.assertEqual(decode_callsign(got[10:16]), "G4KLX")

    def test_no_packets_to_a_legacy_reflector(self):
        gw = self.gateway(startup="M17-M17_C")
        self.assertIsNotNone(self.refl.accept())
        self.refl.collect(5.5, is_packet)  # the unanswered probes
        gw.mmdvm.send_packet(packet("N1ADJ", "NZ0P", "hi"))
        self.assertEqual(self.refl.collect(0.5, is_user_packet), [])


class InfoTextTest(GatewayTest):
    """[General] InfoText=1: a text message to INFO is answered with the link state."""

    def ask(self, gw):
        gw.mmdvm.send_packet(packet("NZ0P", "INFO", "?"))
        reply = gw.mmdvm.recv_until(is_packet, timeout=3.0)
        self.assertIsNotNone(reply, "no reply to INFO")
        fields = packet_text(reply)
        self.assertTrue(fields["crc_ok"])
        self.assertEqual(fields["dst"], "NZ0P")
        self.assertEqual(fields["src"], "N1ADJ   H")
        return fields["text"]

    def test_linked(self):
        gw = self.linked_gateway(extra={"General": {"InfoText": 1}})
        self.assertEqual(self.ask(gw), "N1ADJ H is linked to M17-M17 C")
        self.assertEqual(self.refl.collect(0.3, is_user_packet), [])

    def test_not_linked(self):
        gw = self.gateway(extra={"General": {"InfoText": 1}})
        self.assertEqual(self.ask(gw), "N1ADJ H is not linked to a reflector")

    def test_linking(self):
        gw = self.gateway(startup="M17-M17_C", extra={"General": {"InfoText": 1}})
        self.assertIsNotNone(self.refl.wait_conn())
        self.assertEqual(self.ask(gw), "N1ADJ H is not linked; trying to link to M17-M17 C")

    def test_refused(self):
        gw = self.gateway(startup="M17-M17_C", extra={"General": {"InfoText": 1}})
        self.assertIsNotNone(self.refl.wait_conn())
        self.refl.send(b"NACK")
        time.sleep(0.3)
        self.assertEqual(self.ask(gw), "N1ADJ H is not linked; M17-M17 C refused the link")

    # With PrefixedCommands too, a text message to /INFO or #INFO is answered the same way
    def test_prefixed_info_text(self):
        gw = self.linked_gateway(extra={"General": {"InfoText": 1, "PrefixedCommands": 1}})
        gw.mmdvm.send_packet(packet("NZ0P", "#INFO", "?"))
        reply = gw.mmdvm.recv_until(is_packet, timeout=3.0)
        self.assertIsNotNone(reply, "no reply to #INFO")
        self.assertEqual(packet_text(reply)["text"], "N1ADJ H is linked to M17-M17 C")

    # The reply is on the channel access number the question came on, or a radio set to it may not show it
    def test_reply_uses_the_senders_channel_access_number(self):
        gw = self.linked_gateway(extra={"General": {"InfoText": 1}})
        for can in (0, 5, 15):
            gw.mmdvm.send_packet(packet("NZ0P", "INFO", "?", can=can))
            reply = gw.mmdvm.recv_until(is_packet, timeout=3.0)
            self.assertIsNotNone(reply, f"no reply to INFO on channel access number {can}")
            fields = packet_text(reply)
            self.assertTrue(fields["crc_ok"])
            self.assertEqual(fields["can"], can)
            self.assertEqual(fields["text"], "N1ADJ H is linked to M17-M17 C")

    # Unchanged by default: a packet to INFO goes to the reflector
    def test_off_by_default(self):
        gw = self.linked_gateway()
        sent = packet("NZ0P", "INFO", "?")
        gw.mmdvm.send_packet(sent)
        self.assertEqual(self.refl.recv_until(is_user_packet), sent)
        self.assertIsNone(gw.mmdvm.recv_until(is_packet, timeout=1.5))


class RFCommandTest(GatewayTest):
    def test_rf_link_command(self):
        gw = self.gateway()
        gw.mmdvm.transmit("N1ADJ", "M17-TWO B", frames=3)
        conn = self.refl2.wait_conn()
        self.assertIsNotNone(conn)
        self.assertEqual(conn[10:11], b"B")
        # Once per transmission: one CONN for the three frames (then the 3 s resend)
        self.assertIsNone(self.refl2.recv_until(lambda d: d[:4] == b"CONN", timeout=1.5))

    def test_rf_unlink_command(self):
        gw = self.linked_gateway()
        gw.mmdvm.transmit("N1ADJ", "UNLINK", frames=2)
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"DISC"))

    def test_rf_link_to_the_current_reflector_is_a_transmission(self):
        gw = self.linked_gateway()
        gw.mmdvm.transmit("N1ADJ", "M17-M17 C", frames=2)
        self.assertEqual(len(self.refl.collect(1.0, is_stream)), 2)
        self.assertIsNone(self.refl.recv_until(lambda d: d[:4] in (b"CONN", b"DISC"), timeout=0.5))

    def test_prefixed_info_when_enabled(self):
        gw = self.linked_gateway(extra={"General": {"PrefixedCommands": 1}})
        gw.mmdvm.transmit("N1ADJ", "/INFO", frames=2)
        self.assertEqual(self.refl.collect(0.6, is_stream), [])

    def test_prefixed_info_forwarded_by_default(self):
        gw = self.linked_gateway()
        gw.mmdvm.transmit("N1ADJ", "/INFO", frames=2)
        self.assertEqual(len(self.refl.collect(1.0, is_stream)), 2)

    def test_info_is_not_forwarded(self):
        gw = self.linked_gateway()
        gw.mmdvm.transmit("N1ADJ", "INFO", frames=2)
        self.assertEqual(self.refl.collect(0.6, is_stream), [])


class VoiceTest(GatewayTest):
    def audio(self):
        return os.path.join(SOURCE_DIR, "Audio")

    def test_info_speaks_the_link_state(self):
        gw = self.linked_gateway(voice=True, audio_dir=self.audio())
        gw.mmdvm.collect(4.0, is_stream)  # the "linked to" announcement at startup
        gw.mmdvm.transmit("N1ADJ", "INFO", frames=2)
        frames = gw.mmdvm.collect(12.0, is_stream)
        self.assertGreater(len(frames), 10, "no spoken reply to INFO")
        fields = frame_fields(frames[0])
        self.assertEqual(fields["src"], "N1ADJ")
        self.assertEqual(fields["dst"], "INFO")
        last = [f for f in frames if frame_fields(f)["fn"] & 0x8000]
        self.assertEqual(len(last), 1, f"{len(frames)} frames, {len(last)} marked last")
        self.assertIs(frames[-1], last[0])

    def test_info_text_when_linked(self):
        gw = self.linked_gateway(voice=True, audio_dir=self.audio())
        gw.mmdvm.collect(4.0, is_stream)
        gw.mmdvm.transmit("N1ADJ", "INFO", frames=2)
        self.assertIn("Linked to M17-M17 C", meta_text(gw.mmdvm.collect(12.0, is_stream)))

    # While the reflector hasn't answered, INFO says "linking", not "linked"
    def test_info_while_linking_says_linking(self):
        gw = self.gateway(startup="M17-M17_C", voice=True, audio_dir=self.audio())
        self.assertIsNotNone(self.refl.wait_conn())
        gw.mmdvm.collect(4.0, is_stream)
        gw.mmdvm.transmit("N1ADJ", "INFO", frames=2)
        frames = gw.mmdvm.collect(12.0, is_stream)
        self.assertGreater(len(frames), 10)
        self.assertIn("Linking to M17-M17 C", meta_text(frames))

        # Once linked, INFO says linked again
        self.refl.send(b"ACKN")
        self.refl.answer_probe()
        gw.mmdvm.transmit("N1ADJ", "INFO", frames=2, stream_id=0x2222)
        self.assertIn("Linked to M17-M17 C", meta_text(gw.mmdvm.collect(12.0, is_stream)))

    # Linking again after a DISC is announced, and INFO says "linked" afterwards, not the
    # "not linked" that was said at the DISC
    def test_relink_after_disc_is_spoken_and_info_says_linked(self):
        gw = self.linked_gateway(voice=True, audio_dir=self.audio(), extra={"Network": {"RelinkAfterDisc": 2}})
        gw.mmdvm.collect(4.0, is_stream)
        self.refl.send(b"DISC")
        self.assertIsNotNone(self.refl.wait_conn(timeout=6.0), "no CONN after the DISC")
        self.refl.send(b"ACKN")
        self.refl.answer_probe()
        self.assertIn("Linked to M17-M17 C", meta_text(gw.mmdvm.collect(8.0, is_stream)))
        gw.mmdvm.transmit("N1ADJ", "INFO", frames=2, stream_id=0x3333)
        self.assertIn("Linked to M17-M17 C", meta_text(gw.mmdvm.collect(12.0, is_stream)))

    def test_no_voice_when_disabled(self):
        gw = self.linked_gateway(voice=False)
        gw.mmdvm.transmit("N1ADJ", "INFO", frames=2)
        self.assertEqual(gw.mmdvm.collect(2.0, is_stream), [])


class RevertTest(GatewayTest):
    def test_revert_to_the_startup_reflector_after_the_hang_time(self):
        gw = self.linked_gateway(revert=True, hang_time=2)
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNotNone(self.refl.wait_conn(timeout=6.0), "no return to the startup reflector")

    # A startup reflector with no module isn't linked to at startup, so Revert doesn't link to it
    # later either: with no startup reflector, Revert unlinks after the hang time
    def test_no_revert_to_a_startup_reflector_without_a_module(self):
        gw = self.gateway(startup="M17-M17", revert=True, hang_time=2)
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNone(self.refl.wait_conn(timeout=4.0))
        self.assertIsNotNone(self.refl2.recv_until(lambda d: d[:4] == b"DISC", timeout=2.0))

    def test_no_revert_when_off(self):
        gw = self.linked_gateway(revert=False, hang_time=2)
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNone(self.refl.wait_conn(timeout=4.0))


# A position for the APRS tests: without one nothing is sent
APRS_INFO = {"Latitude": 39.1, "Longitude": -94.6, "Height": 10}


class AprsTest(GatewayTest):
    # Without MQTT the position report goes to [APRS] Address and Port over UDP, a minute after starting
    def test_aprs_goes_over_udp_without_mqtt(self):
        aprs = Endpoint()
        self.addCleanup(aprs.close)
        gw = self.gateway(extra={"APRS": {"Enable": 1, "Address": "127.0.0.1", "Port": aprs.port}, "Info": APRS_INFO})
        report = aprs.recv(timeout=75.0)
        self.assertIsNotNone(report, "no APRS report over UDP")
        self.assertIn(b"N1ADJ", report)
        gw.stop()
        self.assertIn("Opened connection to the APRS Gateway", gw.output())
        self.assertNotIn("connecting to MQTT", gw.output())


class NoMqttTest(GatewayTest):
    # A configuration with no [MQTT] section, like every one from before MQTT, doesn't use MQTT
    def test_no_mqtt_without_the_section(self):
        gw = self.linked_gateway()
        self.assertEqual(gw.command("status"), "m17:conn")
        gw.stop()
        self.assertNotIn("connecting to MQTT", gw.output())

    # A gateway built with make MQTT=0 runs with [MQTT] on, and says why there is no MQTT.
    # Run with E2E_NO_MQTT=1 against such a build.
    def test_a_build_without_mqtt_says_so(self):
        if not os.environ.get("E2E_NO_MQTT"):
            self.skipTest("for a gateway built with make MQTT=0 (E2E_NO_MQTT=1)")
        gw = self.linked_gateway(mqtt_port=1883)
        self.assertEqual(gw.command("status"), "m17:conn")
        gw.stop()
        self.assertIn("built without MQTT", gw.output())
        self.assertNotIn("connecting to MQTT", gw.output())


class MqttBase(GatewayTest):
    """The gateway with a real mosquitto broker. Needs the mosquitto broker installed; set
    E2E_REQUIRE_MQTT=1 to fail instead of skipping without it."""

    # Whether the broker also takes TLS, on a second port. That needs the openssl command, for its certificate.
    TLS = False

    def setUp(self):
        if os.environ.get("E2E_NO_MQTT"):
            self.skipTest("the gateway was built without MQTT (E2E_NO_MQTT=1)")
        if find_broker() is None:
            if os.environ.get("E2E_REQUIRE_MQTT"):
                self.fail("the mosquitto broker isn't installed")
            self.skipTest("the mosquitto broker isn't installed")
        if self.TLS and shutil.which("openssl") is None:
            if os.environ.get("E2E_REQUIRE_MQTT"):
                self.fail("the openssl command isn't installed")
            self.skipTest("the openssl command isn't installed")
        super().setUp()
        self.broker = Broker(tls=self.TLS)
        self.addCleanup(self.broker.close)
        self.client = MqttClient(self.broker.port)
        self.addCleanup(self.client.close)
        self.client.subscribe("m17gw-e2e/#")

    def mqtt_gateway(self, linked=True, **kw):
        """A gateway on the test's broker, linked to M17-M17 C unless told otherwise. The reflector
        answers only once the gateway answers commands over MQTT, so nothing about the link is
        published before the gateway has connected to the broker."""
        kw.setdefault("mqtt_port", self.broker.port)
        if not linked:
            gw = self.gateway(**kw)
            self.assertEqual(self.ask("status"), "m17:disc")
            return gw
        gw = self.gateway(startup="M17-M17_C", **kw)
        self.assertIsNotNone(self.refl.wait_conn(), "no CONN at startup")
        self.assertEqual(self.ask("status"), "m17:disc")
        self.refl.send(b"ACKN")
        self.assertIsNotNone(self.refl.answer_probe(), "no PARROT probe after linking")
        self.assertIsNotNone(self.link(action="linking", reason="established"), "no link message on <Name>/json")
        return gw

    def ask(self, command, timeout=5.0, clear=True):
        """A remote command over MQTT; its answer, or None. Asked again until answered, as the
        gateway may not have subscribed yet."""
        if clear:
            self.client.messages.clear()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.client.publish("m17gw-e2e/command", command)
            answer = self.client.wait_for(lambda t, p, r: t == "m17gw-e2e/response", timeout=1.0)
            if answer is not None:
                return answer[1].decode()
        return None

    def link(self, **want):
        """The next link message with these values."""
        return self.client.wait_json("m17gw-e2e/json", "link",
                                     lambda v: all(v.get(k) == x for k, x in want.items()))

    def retained(self, topic, timeout=3.0):
        """What a client that connects now is sent for the topic: its retained payload, or None."""
        late = MqttClient(self.broker.port, "m17gw-e2e-late")
        try:
            late.subscribe(topic)
            message = late.wait_for(lambda t, p, r: t == topic and r, timeout)
        finally:
            late.close()
        return None if message is None else message[1]


    def state(self, kind, want=lambda s: True, timeout=5.0):
        """The retained <Name>/state/<kind> object, once it is one the predicate accepts. None if it never is."""
        deadline = time.monotonic() + timeout
        while True:
            payload = self.retained(f"m17gw-e2e/state/{kind}", timeout=0.5)
            if payload is not None:
                value = json.loads(payload)[kind]
                if want(value):
                    return value
            if time.monotonic() > deadline:
                return None
            time.sleep(0.1)


    def event(self, timeout=5.0, **want):
        """The next link event with these values."""
        return self.client.wait_json("m17gw-e2e/event/link", "link",
                                     lambda v: all(v.get(k) == x for k, x in want.items()), timeout)


    def telemetry(self, want=lambda t: True, timeout=5.0):
        """The next telemetry message the predicate accepts."""
        return self.client.wait_json("m17gw-e2e/telemetry", "telemetry", want, timeout)


class MqttTest(MqttBase):
    """<Name>/json, <Name>/log, and the remote commands on <Name>/command answered on <Name>/response."""

    # [MQTT] Enable=0 turns MQTT off although the section is there
    def test_enable_0_turns_mqtt_off(self):
        gw = self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port, extra={"MQTT": {"Enable": 0}})
        self.assertIsNotNone(self.refl.accept())
        self.client.publish("m17gw-e2e/command", "status")
        self.client.pump(1.5)
        self.assertEqual([m for m in self.client.messages if m[0] != "m17gw-e2e/command"], [])
        self.assertEqual(gw.command("status"), "m17:conn")
        gw.stop()
        self.assertNotIn("connecting to MQTT", gw.output())

    # Enable=1 says the same as the section alone
    def test_enable_1_is_on(self):
        self.mqtt_gateway(extra={"MQTT": {"Enable": 1}})
        self.assertEqual(self.ask("host"), 'm17:"M17-M17_C"')

    # With MQTT the position report goes to the APRS Gateway's topic, and nothing to the UDP port
    def test_aprs_goes_over_mqtt_with_mqtt(self):
        aprs = Endpoint()
        self.addCleanup(aprs.close)
        self.client.subscribe("aprs-gateway/aprs")
        gw = self.gateway(mqtt_port=self.broker.port,
                          extra={"APRS": {"Enable": 1, "Address": "127.0.0.1", "Port": aprs.port}, "Info": APRS_INFO})
        report = self.client.wait_for(lambda t, p, r: t == "aprs-gateway/aprs", timeout=75.0)
        self.assertIsNotNone(report, "no APRS report over MQTT")
        self.assertIn(b"N1ADJ", report[1])
        self.assertIsNone(aprs.recv(timeout=0.5), "an APRS report went over UDP as well")
        gw.stop()
        self.assertIn("APRS is sent to the APRS Gateway over MQTT", gw.output())

    def test_link_message_when_linked(self):
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port)
        self.assertIsNotNone(self.refl.wait_conn())
        self.assertEqual(self.ask("status"), "m17:disc")
        self.refl.send(b"ACKN")
        link = self.link(action="linking", reason="established")
        self.assertIsNotNone(link, "no link message for the link made at startup")
        self.assertEqual(link["reflector"], "M17-M17")
        self.assertEqual(link["module"], "C")
        self.assertEqual(link["protocol"], "m17")
        self.assertIn("timestamp", link)

    def test_link_message_is_retained(self):
        self.mqtt_gateway()
        late = MqttClient(self.broker.port, "m17gw-e2e-late")
        self.addCleanup(late.close)
        late.subscribe("m17gw-e2e/json")
        message = late.wait_for(lambda t, p, r: t == "m17gw-e2e/json")
        self.assertIsNotNone(message, "a late subscriber got no link message")
        self.assertTrue(message[2], "not marked as retained")
        link = json.loads(message[1])["link"]
        self.assertEqual((link["action"], link["reason"], link["reflector"]), ("linking", "established", "M17-M17"))

    def test_status_and_host(self):
        self.mqtt_gateway()
        self.assertEqual(self.ask("status"), "m17:conn")
        self.assertEqual(self.ask("host"), 'm17:"M17-M17_C"')

    def test_status_and_host_without_a_reflector(self):
        self.mqtt_gateway(linked=False)
        self.assertEqual(self.ask("status"), "m17:disc")
        self.assertEqual(self.ask("host"), 'm17:"NONE"')

    def test_reflector_command_links_and_says_so(self):
        gw = self.mqtt_gateway()
        self.client.messages.clear()
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"DISC"), "no DISC to the old reflector")
        conn = self.refl2.accept()
        self.assertIsNotNone(conn, "no CONN to the new reflector")
        self.assertEqual(conn[10:11], b"A")
        link = self.link(action="linking", reason="remote")
        self.assertIsNotNone(link)
        self.assertEqual((link["reflector"], link["module"]), ("M17-TWO", "A"))
        self.assertIsNotNone(self.link(action="linking", reason="established", reflector="M17-TWO"))
        gw.stop()
        self.assertIn("by remote command over MQTT", gw.output())

    def test_reflector_command_has_no_answer(self):
        self.mqtt_gateway()
        self.client.messages.clear()
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNone(self.client.wait_for(lambda t, p, r: t == "m17gw-e2e/response", timeout=1.0))

    def test_empty_reflector_command_unlinks(self):
        self.mqtt_gateway()
        self.client.messages.clear()
        self.client.publish("m17gw-e2e/command", "Reflector")
        self.assertIsNotNone(self.refl.recv_until(lambda d: d[:4] == b"DISC"))
        link = self.link(action="unlinked", reason="remote")
        self.assertIsNotNone(link)
        self.assertNotIn("reflector", link)
        self.assertEqual(self.ask("status"), "m17:disc")

    def test_commands_work_over_udp_too(self):
        gw = self.mqtt_gateway()
        self.assertEqual(gw.command("status"), "m17:conn")
        self.client.messages.clear()
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNotNone(self.link(action="linking", reason="remote", reflector="M17-TWO"))

    def test_no_commands_when_remote_commands_are_off(self):
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port, remote=False)
        self.assertIsNotNone(self.refl.wait_conn())
        time.sleep(1.0)  # for the gateway to connect to the broker
        self.refl.send(b"ACKN")
        self.assertIsNotNone(self.link(action="linking", reason="established"))
        self.client.publish("m17gw-e2e/command", "status")
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        self.assertIsNone(self.client.wait_for(lambda t, p, r: t == "m17gw-e2e/response", timeout=1.5))
        self.assertIsNone(self.refl2.wait_conn(timeout=1.0))

    # The broker hands a retained command over at every connect, where it would replace
    # [Network] Startup at every start. It is ignored, as m17-gateway does.
    def test_retained_command_is_ignored(self):
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A", retain=True)
        gw = self.mqtt_gateway()
        self.assertIsNone(self.refl2.wait_conn(timeout=1.5), "the retained command was acted on")
        self.assertEqual(self.ask("host"), 'm17:"M17-M17_C"')
        gw.stop()
        self.assertIn('Remote command "Reflector M17-TWO A" over MQTT ignored, it is a retained one', gw.output())

    # As it was before, with [MQTT] RetainedCommands=1
    def test_retained_command_is_acted_on_when_asked_for(self):
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A", retain=True)
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port, extra={"MQTT": {"RetainedCommands": 1}})
        self.assertIsNotNone(self.refl2.accept(), "the retained command wasn't acted on")

    # Published with the retain flag while the gateway is connected, a command reaches it as an
    # ordinary one, and is acted on this once
    def test_command_retained_while_connected_is_acted_on_once(self):
        self.mqtt_gateway()
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A", retain=True)
        self.assertIsNotNone(self.refl2.accept())

    # A command over UDP can't be longer than 99 bytes. One over MQTT that is, is refused.
    def test_command_of_100_bytes_is_refused(self):
        gw = self.mqtt_gateway()
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A".ljust(100))
        self.assertIsNone(self.refl2.wait_conn(timeout=1.5), "acted on")
        self.assertEqual(self.ask("host"), 'm17:"M17-M17_C"')
        gw.stop()
        self.assertIn("Remote command over MQTT refused, it has 100 bytes and the most is 99", gw.output())

    def test_command_of_99_bytes_is_taken(self):
        self.mqtt_gateway()
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A".ljust(99))
        self.assertIsNotNone(self.refl2.accept())

    # A huge one costs one short log line, not a dump of it
    def test_huge_command_is_one_log_line(self):
        gw = self.mqtt_gateway()
        before = len(gw.output())
        self.client.publish("m17gw-e2e/command", "X" * 200000)
        self.assertEqual(self.ask("status"), "m17:conn")
        gw.stop()
        output = gw.output()
        self.assertIn("Remote command over MQTT refused, it has 200000 bytes and the most is 99", output)
        self.assertLess(len(output) - before, 2000)

    def test_rf_link_and_unlink_say_user(self):
        gw = self.mqtt_gateway()
        self.client.messages.clear()
        gw.mmdvm.transmit("N1ADJ", "M17-TWO A", frames=3)
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNotNone(self.link(action="linking", reason="user", reflector="M17-TWO"))
        self.assertIsNotNone(self.link(action="linking", reason="established", reflector="M17-TWO"))
        gw.mmdvm.transmit("N1ADJ", "UNLINK", frames=3, stream_id=0x2222)
        self.assertIsNotNone(self.link(action="unlinked", reason="user"))

    def test_nack_says_rejected(self):
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port)
        self.assertIsNotNone(self.refl.wait_conn())
        self.assertEqual(self.ask("status"), "m17:disc")
        self.refl.send(b"NACK")
        self.assertIsNotNone(self.link(action="failed", reason="rejected"))

    def test_disc_says_failed(self):
        self.mqtt_gateway()
        self.client.messages.clear()
        self.refl.send(b"DISC")
        link = self.link(action="failed")
        self.assertIsNotNone(link)
        self.assertNotIn("reason", link)

    def test_relink_after_disc_says_relinking(self):
        self.mqtt_gateway(extra={"Network": {"RelinkAfterDisc": 2}})
        self.client.messages.clear()
        self.refl.send(b"DISC")
        self.assertIsNotNone(self.link(action="failed"))
        link = self.link(action="relinking")
        self.assertIsNotNone(link, "no link message for linking again")
        self.assertEqual((link["reflector"], link["module"]), ("M17-M17", "C"))
        self.assertIsNotNone(self.refl.accept())
        self.assertIsNotNone(self.link(action="linking", reason="established"))

    def test_revert_says_timer(self):
        gw = self.mqtt_gateway(revert=True, hang_time=2)
        self.client.messages.clear()
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNotNone(self.link(action="linking", reason="timer", reflector="M17-M17"), "no link message for the revert")

    def test_stop_says_unlinked_and_stopping(self):
        gw = self.mqtt_gateway()
        self.client.messages.clear()
        gw.stop()
        self.assertIsNotNone(self.link(action="unlinked", reason="shutdown"))
        status = self.client.wait_json("m17gw-e2e/json", "status")
        self.assertIsNotNone(status)
        self.assertEqual(status["message"], "M17Gateway is stopping")

    def test_log_lines_with_mqtt_level(self):
        gw = self.mqtt_gateway(extra={"Log": {"MQTTLevel": 1}})
        self.client.messages.clear()
        gw.command("Reflector M17-TWO A", reply=False)
        line = self.client.wait_for(lambda t, p, r: t == "m17gw-e2e/log" and b"Switched to reflector M17-TWO" in p)
        self.assertIsNotNone(line, "the log line didn't arrive on <Name>/log")

    def test_no_log_lines_by_default(self):
        gw = self.mqtt_gateway()
        self.client.messages.clear()
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNone(self.client.wait_for(lambda t, p, r: t == "m17gw-e2e/log", timeout=1.0))

    # WaitForClear holds a Reflector command over MQTT as it does one over UDP
    def test_wait_for_clear_holds_a_command_over_mqtt(self):
        gw = self.mqtt_gateway(extra={"Remote Commands": {"WaitForClear": 1}})
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 50})
        sender.start()
        time.sleep(0.5)
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        self.assertIsNone(self.refl2.wait_conn(timeout=1.0), "acted on during the transmission")
        sender.join()
        self.assertIsNotNone(self.refl2.accept(timeout=4.0), "not acted on after the transmission")
        gw.stop()
        self.assertIn('"Reflector M17-TWO A" over MQTT held until the channel is clear', gw.output())
        self.assertIn("by remote command over MQTT", gw.output())

    def test_without_wait_for_clear_a_command_over_mqtt_acts_at_once(self):
        gw = self.mqtt_gateway()
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 50})
        sender.start()
        time.sleep(0.5)
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        self.assertIsNotNone(self.refl2.accept(timeout=1.0), "not acted on at once")
        sender.join()


class MqttAvailabilityTest(MqttBase):
    """<Name>/availability: online while the gateway is connected to the broker, offline when it isn't."""

    def test_online_is_retained(self):
        self.mqtt_gateway(linked=False)
        self.assertEqual(self.retained("m17gw-e2e/availability"), b"online")

    def test_offline_when_stopped(self):
        gw = self.mqtt_gateway()
        gw.stop()
        self.assertEqual(self.retained("m17gw-e2e/availability"), b"offline")

    # Killed, the gateway can't say anything: the broker does, with the last will
    def test_offline_when_killed(self):
        gw = self.mqtt_gateway()
        self.assertEqual(self.retained("m17gw-e2e/availability"), b"online")
        self.client.messages.clear()
        gw.stop(sig=signal.SIGKILL)
        message = self.client.wait_for(lambda t, p, r: t == "m17gw-e2e/availability")
        self.assertIsNotNone(message, "the broker didn't publish the last will")
        self.assertEqual(message[1], b"offline")
        self.assertEqual(self.retained("m17gw-e2e/availability"), b"offline")

    # A broker that restarts has forgotten everything retained, the gateway says online again
    def test_online_again_after_a_broker_restart(self):
        self.mqtt_gateway()
        self.broker.restart()
        self.assertIsNone(self.retained("m17gw-e2e/availability", timeout=0.3), "the broker kept the message")
        deadline = time.monotonic() + 15.0
        payload = None
        while payload is None and time.monotonic() < deadline:
            payload = self.retained("m17gw-e2e/availability", timeout=1.0)
        self.assertEqual(payload, b"online")

    # The gateway stops before it has started properly, here with a repeater address that doesn't
    # resolve: it must not be left online. (It says offline if it had reached the broker by then.)
    def test_not_online_when_startup_fails(self):
        gw = self.gateway(mqtt_port=self.broker.port, extra={"General": {"RptAddress": "no-such-host.invalid"}})
        gw.proc.wait(20.0)
        reached = "on_connect: Connection Accepted" in gw.output()
        self.assertEqual(self.retained("m17gw-e2e/availability", timeout=1.0), b"offline" if reached else None)


class MqttStateTest(MqttBase):
    """<Name>/state/link and <Name>/state/info: retained, whole, and published again at every connect."""

    def test_link_state_when_linked(self):
        self.mqtt_gateway()
        link = self.state("link", lambda s: s["state"] == "linked")
        self.assertIsNotNone(link, "no linked state for a client that connects later")
        self.assertEqual((link["reflector"], link["module"], link["protocol"]), ("M17-M17", "C", "m17"))
        # The link message it is made from, whole
        self.assertEqual((link["action"], link["reason"]), ("linking", "established"))
        self.assertEqual(link["schema"], 1)
        self.assertRegex(link["since"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z$")
        self.assertRegex(link["timestamp"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z$")
        self.assertNotIn("held_command", link)

    # The link message on <Name>/json is as it was
    def test_link_message_on_json_is_unchanged(self):
        self.mqtt_gateway()
        link = json.loads(self.retained("m17gw-e2e/json"))["link"]
        self.assertEqual(sorted(link), ["action", "module", "protocol", "reason", "reflector", "timestamp"])

    def test_linking_then_linked(self):
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port)
        self.assertIsNotNone(self.refl.wait_conn())
        linking = self.state("link", lambda s: s["state"] == "linking")
        self.assertIsNotNone(linking, "no linking state before the reflector answers")
        self.assertEqual((linking["reflector"], linking["module"]), ("M17-M17", "C"))
        time.sleep(0.05)
        self.refl.send(b"ACKN")
        linked = self.state("link", lambda s: s["state"] == "linked")
        self.assertIsNotNone(linked)
        self.assertGreater(linked["since"], linking["since"])

    def test_unlinked_with_no_startup_reflector(self):
        self.mqtt_gateway(linked=False)
        link = self.state("link")
        self.assertIsNotNone(link)
        self.assertEqual(link["state"], "unlinked")
        self.assertNotIn("reflector", link)

    def test_refused_after_a_nack(self):
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port)
        self.assertIsNotNone(self.refl.wait_conn())
        self.assertEqual(self.ask("status"), "m17:disc")
        self.refl.send(b"NACK")
        link = self.state("link", lambda s: s["state"] == "refused")
        self.assertIsNotNone(link, "no refused state after a NACK")
        self.assertEqual(link["reflector"], "M17-M17")

    def test_failed_after_a_disc(self):
        self.mqtt_gateway()
        self.refl.send(b"DISC")
        link = self.state("link", lambda s: s["state"] == "failed")
        self.assertIsNotNone(link, "no failed state after a DISC")
        self.assertEqual(link["reflector"], "M17-M17")

    def test_unlinked_after_a_remote_unlink(self):
        self.mqtt_gateway()
        self.client.publish("m17gw-e2e/command", "Reflector")
        link = self.state("link", lambda s: s["state"] == "unlinked")
        self.assertIsNotNone(link)
        self.assertEqual(link["reason"], "remote")

    # since is when the state became what it is, not when the last message was
    def test_since_moves_with_the_state(self):
        gw = self.mqtt_gateway()
        first = self.state("link", lambda s: s["state"] == "linked")
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        second = self.state("link", lambda s: s["state"] == "linked" and s["reflector"] == "M17-TWO")
        self.assertIsNotNone(second)
        self.assertGreater(second["since"], first["since"])
        # Asked for the same reflector again, nothing changes
        gw.command("Reflector M17-TWO A", reply=False)
        time.sleep(0.5)
        self.assertEqual(self.state("link"), second)

    def test_unlinked_after_stopping(self):
        gw = self.mqtt_gateway()
        gw.stop()
        link = self.state("link")
        self.assertEqual((link["state"], link["reason"]), ("unlinked", "shutdown"))

    # The broker restarts and has forgotten everything: the state is there again without the link changing
    def test_state_again_after_a_broker_restart(self):
        gw = self.mqtt_gateway()
        before = self.state("link", lambda s: s["state"] == "linked")
        self.assertIsNotNone(self.state("info"))
        self.broker.restart()
        self.assertIsNone(self.retained("m17gw-e2e/state/link", timeout=0.3), "the broker kept the message")
        after = self.state("link", timeout=15.0)
        self.assertIsNotNone(after, "no link state after the broker restarted")
        self.assertEqual(after, before)
        self.assertIsNotNone(self.state("info"), "no info after the broker restarted")
        gw.stop()
        self.assertEqual(gw.output().count("Linked to M17-M17"), 1)

    def test_held_command_shows_and_clears(self):
        gw = self.mqtt_gateway(extra={"Remote Commands": {"WaitForClear": 1}})
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 75})
        sender.start()
        time.sleep(0.5)
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        held = self.state("link", lambda s: "held_command" in s, timeout=2.0)
        self.assertIsNotNone(held, "the held command doesn't show")
        self.assertEqual(held["held_command"], "Reflector M17-TWO A")
        self.assertEqual((held["state"], held["reflector"]), ("linked", "M17-M17"))
        sender.join()
        self.assertIsNotNone(self.refl2.accept(timeout=4.0))
        link = self.state("link", lambda s: s["state"] == "linked" and s["reflector"] == "M17-TWO")
        self.assertIsNotNone(link)
        self.assertNotIn("held_command", link)

    def test_held_command_replaced_by_a_newer_one(self):
        gw = self.mqtt_gateway(extra={"Remote Commands": {"WaitForClear": 1}})
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 75})
        sender.start()
        time.sleep(0.5)
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        self.assertIsNotNone(self.state("link", lambda s: s.get("held_command") == "Reflector M17-TWO A", timeout=2.0))
        self.client.publish("m17gw-e2e/command", "Reflector")
        self.assertIsNotNone(self.state("link", lambda s: s.get("held_command") == "Reflector", timeout=2.0))
        sender.join()

    def test_info(self):
        self.mqtt_gateway(extra={"Remote Commands": {"WaitForClear": 1}, "Network": {"RelinkAfterDisc": 30}})
        info = self.state("info")
        self.assertIsNotNone(info, "no info for a client that connects later")
        self.assertEqual((info["program"], info["callsign"], info["suffix"], info["schema"]), ("M17Gateway", "N1ADJ", "H", 1))
        self.assertTrue(info["version"])
        self.assertRegex(info["commit"], r"^[0-9a-f]{7}$")
        self.assertRegex(info["started"], r"^\d{4}-\d\d-\d\dT")
        self.assertIn("gpsd", info["options"])
        features = info["features"]
        self.assertEqual(features["startup"], "M17-M17 C")
        self.assertIs(features["remote_commands"], True)
        self.assertIs(features["wait_for_clear"], True)
        self.assertIs(features["retained_commands"], False)
        self.assertEqual(features["relink_after_disc"], 30)
        self.assertIs(features["voice"], False)


class MqttEventTest(MqttBase):
    """<Name>/event/link: each change of the link as it happens, with what caused it. Not retained."""

    def test_startup_and_accepted(self):
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port)
        self.assertIsNotNone(self.refl.wait_conn())
        self.assertEqual(self.ask("status"), "m17:disc")
        self.client.messages.clear()
        self.refl.send(b"ACKN")
        event = self.event(cause="accepted")
        self.assertIsNotNone(event, "no event for the reflector accepting the link")
        self.assertEqual((event["state"], event["reflector"], event["module"], event["schema"]), ("linked", "M17-M17", "C", 1))
        self.assertNotIn("by", event)
        self.assertRegex(event["timestamp"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z$")

    def test_not_retained(self):
        self.mqtt_gateway()
        self.assertIsNone(self.retained("m17gw-e2e/event/link", timeout=1.0))

    def test_command_over_mqtt(self):
        self.mqtt_gateway()
        self.client.messages.clear()
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        event = self.event(cause="command")
        self.assertIsNotNone(event)
        self.assertEqual((event["state"], event["by"], event["reflector"], event["module"]), ("linking", "mqtt", "M17-TWO", "A"))
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNotNone(self.event(cause="accepted", reflector="M17-TWO"))

    def test_command_over_udp(self):
        gw = self.mqtt_gateway()
        self.client.messages.clear()
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.event(cause="command", by="udp", state="linking", reflector="M17-TWO"))

    # The event for leaving a reflector names it, which the link message doesn't
    def test_unlink_by_command(self):
        self.mqtt_gateway()
        self.client.messages.clear()
        self.client.publish("m17gw-e2e/command", "Reflector")
        event = self.event(cause="command")
        self.assertIsNotNone(event)
        self.assertEqual((event["state"], event["by"]), ("unlinked", "mqtt"))

    def test_link_and_unlink_from_a_radio(self):
        gw = self.mqtt_gateway()
        self.client.messages.clear()
        gw.mmdvm.transmit("N1ADJ", "M17-TWO A", frames=3)
        event = self.event(cause="rf")
        self.assertIsNotNone(event)
        self.assertEqual((event["state"], event["by"], event["reflector"], event["module"]), ("linking", "N1ADJ", "M17-TWO", "A"))
        self.assertIsNotNone(self.refl2.accept())
        self.assertIsNotNone(self.event(cause="accepted"))
        gw.mmdvm.transmit("W1AW", "UNLINK", frames=3, stream_id=0x2222)
        event = self.event(cause="rf")
        self.assertIsNotNone(event)
        self.assertEqual((event["state"], event["by"], event["reflector"]), ("unlinked", "W1AW", "M17-TWO"))

    def test_nack(self):
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port)
        self.assertIsNotNone(self.refl.wait_conn())
        self.assertEqual(self.ask("status"), "m17:disc")
        self.client.messages.clear()
        self.refl.send(b"NACK")
        event = self.event(cause="nack")
        self.assertIsNotNone(event)
        self.assertEqual((event["state"], event["reflector"]), ("refused", "M17-M17"))

    def test_disc_and_linking_again(self):
        self.mqtt_gateway(extra={"Network": {"RelinkAfterDisc": 2}})
        self.client.messages.clear()
        self.refl.send(b"DISC")
        event = self.event(cause="disc")
        self.assertIsNotNone(event)
        self.assertEqual((event["state"], event["reflector"]), ("failed", "M17-M17"))
        event = self.event(cause="relink_after_disc")
        self.assertIsNotNone(event)
        self.assertEqual((event["state"], event["reflector"]), ("linking", "M17-M17"))

    def test_revert_for_inactivity(self):
        gw = self.mqtt_gateway(revert=True, hang_time=2)
        self.client.messages.clear()
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        event = self.event(cause="inactivity")
        self.assertIsNotNone(event, "no event for the revert")
        self.assertEqual((event["state"], event["reflector"]), ("linking", "M17-M17"))

    def test_stopping(self):
        gw = self.mqtt_gateway()
        self.client.messages.clear()
        gw.stop()
        event = self.event(cause="shutdown")
        self.assertIsNotNone(event)
        self.assertEqual(event["state"], "unlinked")

    # Slow, two minutes: a reflector that doesn't answer is tried again after a minute, and one that
    # goes quiet is linked to again after a minute
    def test_timeout_and_lost(self):
        self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port, extra={"MQTT": {"Telemetry": 1}})
        self.assertIsNotNone(self.refl.wait_conn())
        self.assertEqual(self.ask("status"), "m17:disc")
        self.client.messages.clear()
        event = self.event(cause="timeout", timeout=75.0)
        self.assertIsNotNone(event, "no event for the attempt that wasn't answered")
        self.assertEqual((event["state"], event["reflector"]), ("linking", "M17-M17"))
        # The CONNs of the first minute are still waiting to be read: answer one sent after it
        self.refl.collect(1.0)
        self.assertIsNotNone(self.refl.accept(timeout=10.0), "not tried again")
        self.assertIsNotNone(self.event(cause="accepted"))
        event = self.event(cause="lost", timeout=75.0)
        self.assertIsNotNone(event, "no event for the reflector going quiet")
        self.assertEqual((event["state"], event["reflector"]), ("linking", "M17-M17"))
        # And both are counted: three attempts, one not answered, one accepted, and that link lost
        counts = self.telemetry(lambda t: t["link_lost"] == 1)
        self.assertIsNotNone(counts, "the lost link isn't counted")
        self.assertEqual((counts["link_attempts"], counts["link_timeouts"], counts["link_accepted"], counts["linked"]), (3, 1, 1, 0))


class MqttTelemetryTest(MqttBase):
    """<Name>/telemetry: counters and gauges every [MQTT] Telemetry seconds. Numbers only, not retained."""

    FAST = {"MQTT": {"Telemetry": 1}}

    def test_arrives_each_interval(self):
        self.mqtt_gateway(extra=self.FAST)
        self.client.messages.clear()
        first = self.telemetry()
        self.assertIsNotNone(first, "no telemetry")
        started = time.monotonic()
        second = self.telemetry()
        self.assertIsNotNone(second, "no second telemetry")
        self.assertLess(time.monotonic() - started, 2.0)
        self.assertEqual(first["schema"], 1)
        self.assertRegex(first["timestamp"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z$")

    # Nothing but numbers, so nothing that names a station
    def test_numbers_only(self):
        self.mqtt_gateway(extra=self.FAST)
        message = self.telemetry()
        del message["timestamp"]
        self.assertGreater(len(message), 15)
        for key, value in message.items():
            self.assertIs(type(value), int, key)
            self.assertGreaterEqual(value, 0, key)

    def test_not_retained(self):
        self.mqtt_gateway(extra=self.FAST)
        self.assertIsNotNone(self.telemetry())
        self.assertIsNone(self.retained("m17gw-e2e/telemetry", timeout=1.0))

    def test_off_with_0(self):
        self.mqtt_gateway(extra={"MQTT": {"Telemetry": 0}})
        self.assertIsNone(self.telemetry(timeout=2.5))

    # Every minute unless told otherwise, so none in the first seconds
    def test_not_every_second_by_default(self):
        self.mqtt_gateway()
        self.assertIsNone(self.telemetry(timeout=2.5))
        self.assertEqual(self.state("info")["features"]["telemetry"], 60)

    def test_gauges_when_linked(self):
        self.mqtt_gateway(extra=self.FAST)
        message = self.telemetry(lambda t: t["link_uptime"] >= 1)
        self.assertIsNotNone(message, "the time linked doesn't count up")
        self.assertEqual((message["linked"], message["hosts"], message["mqtt_connects"]), (1, 2, 1))
        self.assertGreaterEqual(message["uptime"], 1)
        self.assertLessEqual(message["link_uptime"], message["uptime"])
        self.assertLess(message["hosts_age"], 30)
        self.assertEqual((message["link_attempts"], message["link_accepted"]), (1, 1))

    def test_gauges_when_not_linked(self):
        self.mqtt_gateway(linked=False, extra=self.FAST)
        message = self.telemetry()
        self.assertEqual((message["linked"], message["link_uptime"], message["link_attempts"]), (0, 0, 0))

    def test_traffic_is_counted(self):
        gw = self.mqtt_gateway(extra=self.FAST)
        gw.mmdvm.transmit("N1ADJ", "ALL", frames=5)
        gw.mmdvm.transmit("N1ADJ", "ALL", frames=3, stream_id=0x2222)
        for fn in range(4):
            self.refl.send(stream_frame("G4KLX", "M17-M17 C", fn, last=(fn == 3), stream_id=0x3333))
            time.sleep(0.04)
        gw.mmdvm.send_packet(packet("N1ADJ", "NZ0P", "hi"))
        self.refl.send(packet("G4KLX", "N1ADJ", "hi"))
        self.refl.send(packet("G4KLX", "N1ADJ", "again"))
        message = self.telemetry(lambda t: t["net_packets"] == 2 and t["rf_packets"] == 1)
        self.assertIsNotNone(message, "the packets aren't counted")
        self.assertEqual((message["rf_frames"], message["rf_streams"]), (8, 2))
        self.assertEqual((message["net_frames"], message["net_streams"]), (4, 1))

    # A stream whose last frame is lost ends where the next one starts
    def test_stream_without_its_last_frame(self):
        gw = self.mqtt_gateway(extra=self.FAST)
        for fn in range(3):
            self.refl.send(stream_frame("G4KLX", "M17-M17 C", fn, stream_id=0x3333))
        for fn in range(3):
            self.refl.send(stream_frame("G4KLX", "M17-M17 C", fn, last=(fn == 2), stream_id=0x4444))
        message = self.telemetry(lambda t: t["net_frames"] == 6)
        self.assertIsNotNone(message)
        self.assertEqual(message["net_streams"], 2)

    def test_commands_are_counted(self):
        gw = self.mqtt_gateway(extra=self.FAST)
        base = self.telemetry()["commands_accepted"]  # the status commands asked while starting
        self.assertEqual(gw.command("status"), "m17:conn")
        self.assertEqual(self.ask("host", clear=False), 'm17:"M17-M17_C"')
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        gw.command("bogus", reply=False)
        self.client.publish("m17gw-e2e/command", "X" * 100)
        message = self.telemetry(lambda t: t["commands_refused"] == 2)
        self.assertIsNotNone(message, "the refused commands aren't counted")
        self.assertEqual(message["commands_accepted"] - base, 3)
        self.assertEqual(message["commands_held"], 0)
        self.assertEqual((message["link_attempts"], message["link_accepted"]), (2, 2))

    def test_retained_command_is_counted_as_refused(self):
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A", retain=True)
        self.mqtt_gateway(extra=self.FAST)
        self.assertIsNotNone(self.telemetry(lambda t: t["commands_refused"] == 1))

    def test_held_command_is_counted(self):
        gw = self.mqtt_gateway(extra={"MQTT": {"Telemetry": 1}, "Remote Commands": {"WaitForClear": 1}})
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 50})
        sender.start()
        time.sleep(0.5)
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        self.assertIsNotNone(self.telemetry(lambda t: t["commands_held"] == 1), "the held command isn't counted")
        sender.join()
        self.assertIsNotNone(self.refl2.accept(timeout=4.0))

    def test_refused_and_disconnected_links_are_counted(self):
        gw = self.mqtt_gateway(extra=self.FAST)
        self.refl.send(b"DISC")
        self.assertIsNotNone(self.telemetry(lambda t: t["link_disconnects"] == 1 and t["linked"] == 0))
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.wait_conn())
        self.refl2.send(b"NACK")
        message = self.telemetry(lambda t: t["link_refused"] == 1)
        self.assertIsNotNone(message, "the refused link isn't counted")
        self.assertEqual((message["link_attempts"], message["link_accepted"], message["linked"]), (2, 1, 0))

    def test_connects_are_counted(self):
        self.mqtt_gateway(extra=self.FAST)
        self.broker.restart()
        again = MqttClient(self.broker.port, "m17gw-e2e-again")
        self.addCleanup(again.close)
        again.subscribe("m17gw-e2e/telemetry")
        message = again.wait_json("m17gw-e2e/telemetry", "telemetry", timeout=15.0)
        self.assertIsNotNone(message, "no telemetry after the broker restarted")
        self.assertEqual(message["mqtt_connects"], 2)


class MqttStreamTest(MqttBase):
    """The frames missing from the reflector's streams: counted in the telemetry, and with
    [MQTT] StreamEvents=1 a message on <Name>/event/stream as each stream ends."""

    EVENTS = {"MQTT": {"Telemetry": 1, "StreamEvents": 1}}

    def stream(self, numbers, last=True, stream_id=0x3333, src="G4KLX"):
        """Frames with these numbers from the reflector, the final one marked as the last unless told otherwise."""
        for i, fn in enumerate(numbers):
            self.refl.send(stream_frame(src, "M17-M17 C", fn, last=(last and i == len(numbers) - 1), stream_id=stream_id))
            time.sleep(0.04)

    def stream_event(self, timeout=5.0, **want):
        return self.client.wait_json("m17gw-e2e/event/stream", "stream",
                                     lambda v: all(v.get(k) == x for k, x in want.items()), timeout)

    def test_whole_stream_has_nothing_missing(self):
        self.mqtt_gateway(extra=self.EVENTS)
        self.stream(range(10))
        event = self.stream_event()
        self.assertIsNotNone(event, "no event for the stream")
        self.assertEqual((event["frames"], event["frames_missing"], event["complete"]), (10, 0, True))
        self.assertEqual((event["source"], event["src_callsign"], event["reflector"], event["module"]), ("network", "G4KLX", "M17-M17", "C"))
        self.assertEqual(event["schema"], 1)
        self.assertGreaterEqual(event["duration"], 0.3)
        self.assertLess(event["duration"], 2.0)
        self.assertEqual(self.telemetry(lambda t: t["net_frames"] == 10)["net_frames_missing"], 0)

    def test_frames_left_out_are_missing(self):
        self.mqtt_gateway(extra=self.EVENTS)
        self.stream([0, 1, 2, 5, 6, 8, 9])
        event = self.stream_event()
        self.assertIsNotNone(event)
        self.assertEqual((event["frames"], event["frames_missing"], event["complete"]), (7, 3, True))
        message = self.telemetry(lambda t: t["net_frames"] == 7)
        self.assertEqual((message["net_frames_missing"], message["net_streams"]), (3, 1))

    # Counted without the events too, which are off unless asked for
    def test_no_events_by_default(self):
        self.mqtt_gateway(extra={"MQTT": {"Telemetry": 1}})
        self.stream([0, 1, 4, 5])
        message = self.telemetry(lambda t: t["net_frames"] == 4)
        self.assertIsNotNone(message)
        self.assertEqual(message["net_frames_missing"], 2)
        self.assertIsNone(self.stream_event(timeout=1.5))
        self.assertIs(self.state("info")["features"]["stream_events"], False)

    # Joined part of the way through: what came before isn't missing
    def test_stream_joined_late(self):
        self.mqtt_gateway(extra=self.EVENTS)
        self.stream(range(50, 56))
        event = self.stream_event()
        self.assertIsNotNone(event)
        self.assertEqual((event["frames"], event["frames_missing"]), (6, 0))

    def test_repeated_frame_is_not_a_gap(self):
        self.mqtt_gateway(extra=self.EVENTS)
        self.stream([0, 1, 2, 1, 3, 4])
        event = self.stream_event()
        self.assertIsNotNone(event)
        self.assertEqual((event["frames"], event["frames_missing"]), (6, 0))

    # The last frame lost: the stream ends after a second of silence, and says it wasn't complete
    def test_stream_without_its_last_frame(self):
        self.mqtt_gateway(extra=self.EVENTS)
        self.stream([0, 1, 3], last=False)
        self.assertIsNone(self.stream_event(timeout=0.5), "ended before the second of silence")
        event = self.stream_event(timeout=3.0)
        self.assertIsNotNone(event, "no event for a stream that never ended")
        self.assertEqual((event["frames"], event["frames_missing"], event["complete"]), (3, 1, False))
        self.assertLess(event["duration"], 0.5)

    # Or at once when the next stream starts
    def test_stream_cut_short_by_the_next(self):
        self.mqtt_gateway(extra=self.EVENTS)
        self.stream([0, 1, 2], last=False)
        self.stream([0, 1, 2, 3], stream_id=0x4444, src="W1AW")
        first = self.stream_event(src_callsign="G4KLX")
        self.assertIsNotNone(first)
        self.assertEqual((first["frames"], first["complete"]), (3, False))
        second = self.stream_event(src_callsign="W1AW")
        self.assertIsNotNone(second)
        self.assertEqual((second["frames"], second["frames_missing"], second["complete"]), (4, 0, True))

    def test_not_retained(self):
        self.mqtt_gateway(extra=self.EVENTS)
        self.stream(range(3))
        self.assertIsNotNone(self.stream_event())
        self.assertIsNone(self.retained("m17gw-e2e/event/stream", timeout=1.0))


class MqttTlsTest(MqttBase):
    """[MQTT] TLS=1: the connection to the broker with TLS, and only to a broker whose certificate checks."""

    TLS = True

    def tls(self, **keys):
        return {"MQTT": dict({"TLS": 1}, **keys)}

    # The test's own client uses the broker's other port, without TLS: the messages are the same
    def test_connects_with_the_authority_that_issued_the_certificate(self):
        gw = self.mqtt_gateway(mqtt_port=self.broker.tls_port, extra=self.tls(CAFile=self.broker.ca))
        self.assertEqual(self.ask("host"), 'm17:"M17-M17_C"')
        self.assertEqual(self.retained("m17gw-e2e/availability"), b"online")
        self.assertIs(self.state("info")["features"]["tls"], True)
        gw.stop()
        self.assertNotIn("certificate verify failed", gw.output())

    def test_refuses_a_certificate_from_another_authority(self):
        gw = self.gateway(startup="M17-M17_C", mqtt_port=self.broker.tls_port, extra=self.tls(CAFile=self.broker.other_ca))
        self.assertIsNotNone(self.refl.accept())
        self.assertIsNone(self.retained("m17gw-e2e/availability", timeout=3.0), "connected to a broker it can't check")
        # And carries on without MQTT
        self.assertEqual(gw.command("status"), "m17:conn")
        gw.stop()
        self.assertIn("certificate verify failed", gw.output())
        self.assertNotIn("on_connect: Connection Accepted", gw.output())

    # With no CAFile the authorities the system trusts are used, and the test's own isn't one of them
    def test_refuses_an_unknown_authority_without_a_ca_file(self):
        gw = self.gateway(startup="M17-M17_C", mqtt_port=self.broker.tls_port, extra=self.tls())
        self.assertIsNotNone(self.refl.accept())
        self.assertIsNone(self.retained("m17gw-e2e/availability", timeout=3.0), "connected to a broker it can't check")
        gw.stop()
        self.assertNotIn("on_connect: Connection Accepted", gw.output())

    # The failure is said once, not at every attempt, which is every second or so
    def test_says_why_once(self):
        gw = self.gateway(mqtt_port=self.broker.tls_port, extra=self.tls(CAFile=self.broker.other_ca))
        time.sleep(5.0)
        gw.stop()
        self.assertEqual(gw.output().count("certificate verify failed"), 1)

    # A CA file that isn't there: no MQTT, rather than MQTT without TLS
    def test_no_mqtt_when_the_ca_file_is_missing(self):
        gw = self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port, extra=self.tls(CAFile="/no/such/ca.pem"))
        self.assertIsNotNone(self.refl.accept())
        self.assertIsNone(self.retained("m17gw-e2e/availability", timeout=2.0), "connected without TLS")
        self.assertEqual(gw.command("status"), "m17:conn")
        gw.stop()
        self.assertIn("the CA file /no/such/ca.pem can't be read", gw.output())
        self.assertIn("Unable to start MQTT, continuing without it", gw.output())

    # TLS asked for on a port that doesn't take it: no connection, and not one without TLS
    def test_no_connection_to_a_port_without_tls(self):
        gw = self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port, extra=self.tls(CAFile=self.broker.ca))
        self.assertIsNotNone(self.refl.accept())
        self.assertIsNone(self.retained("m17gw-e2e/availability", timeout=3.0), "connected without TLS")
        gw.stop()
        self.assertNotIn("on_connect: Connection Accepted", gw.output())

    # Without TLS=1 the TLS port is of no use, and the plain one works as ever
    def test_without_tls_nothing_changes(self):
        self.mqtt_gateway()
        self.assertIs(self.state("info")["features"]["tls"], False)


class TextCommandTest(GatewayTest):
    """[Remote Commands] Text=1: the remote command Text sends a text message to RF from the gateway."""

    ON = {"Remote Commands": {"Text": 1, "TextInterval": 5}}

    def sent(self, gw, timeout=3.0):
        """The next text message the gateway gives MMDVMHost to transmit: its fields, or None."""
        data = gw.mmdvm.recv_until(is_packet, timeout=timeout)
        return None if data is None else packet_text(data)

    # Off unless asked for: Text is an unknown command, as it always was
    def test_off_by_default(self):
        gw = self.linked_gateway()
        gw.command("Text ALL Net at eight", reply=False)
        self.assertIsNone(self.sent(gw, timeout=1.5), "the gateway transmitted")
        gw.stop()
        self.assertIn("Invalid remote command received", gw.output())

    def test_to_everyone(self):
        gw = self.linked_gateway(extra=self.ON)
        gw.command("Text ALL Net at eight", reply=False)
        fields = self.sent(gw)
        self.assertIsNotNone(fields, "nothing sent to RF")
        self.assertEqual((fields["dst"], fields["src"], fields["text"], fields["can"]), ("ALL      ", "N1ADJ   H", "Net at eight", 0))
        self.assertTrue(fields["crc_ok"])
        gw.stop()
        self.assertIn('Sending text message to RF: to ALL, "Net at eight", by remote command', gw.output())

    def test_to_a_callsign_on_the_configured_can(self):
        gw = self.linked_gateway(extra={"Remote Commands": {"Text": 1, "TextCAN": 7}})
        gw.command("Text nz0p Hello, Derek", reply=False)
        fields = self.sent(gw)
        self.assertIsNotNone(fields)
        self.assertEqual((fields["dst"], fields["text"], fields["can"]), ("NZ0P", "Hello, Derek", 7))

    # It works without a reflector, and nothing of it goes to one
    def test_only_to_rf(self):
        gw = self.linked_gateway(extra=self.ON)
        self.refl.collect(0.3)
        gw.command("Text ALL Net at eight", reply=False)
        self.assertIsNotNone(self.sent(gw))
        self.assertIsNone(self.refl.recv_until(is_user_packet, timeout=1.0), "the text went to the reflector")

    def test_without_a_reflector(self):
        gw = self.gateway(extra=self.ON)
        gw.command("Text ALL Net at eight", reply=False)
        self.assertIsNotNone(self.sent(gw))

    # Never over a transmission, also without WaitForClear
    def test_waits_for_a_clear_channel(self):
        gw = self.linked_gateway(extra=self.ON)
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 50})
        sender.start()
        time.sleep(0.5)
        gw.command("Text ALL Net at eight", reply=False)
        self.assertIsNone(self.sent(gw, timeout=1.0), "sent while a radio was transmitting")
        sender.join()
        fields = self.sent(gw, timeout=4.0)
        self.assertIsNotNone(fields, "not sent once the channel was clear")
        self.assertEqual(fields["text"], "Net at eight")
        gw.stop()
        self.assertIn("held until the channel is clear", gw.output())

    # Only one waits: a second is refused, it doesn't replace the first
    def test_one_waits_at_a_time(self):
        gw = self.linked_gateway(extra=self.ON)
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 50})
        sender.start()
        time.sleep(0.5)
        gw.command("Text ALL first", reply=False)
        gw.command("Text ALL second", reply=False)
        sender.join()
        self.assertEqual(self.sent(gw, timeout=4.0)["text"], "first")
        self.assertIsNone(self.sent(gw, timeout=1.5))
        gw.stop()
        self.assertIn("Remote command Text refused: busy", gw.output())

    # At most one every TextInterval seconds
    def test_rate_limit(self):
        gw = self.linked_gateway(extra=self.ON)
        gw.command("Text ALL one", reply=False)
        self.assertEqual(self.sent(gw)["text"], "one")
        gw.command("Text ALL two", reply=False)
        self.assertIsNone(self.sent(gw, timeout=1.5), "a second one within the interval")
        time.sleep(4.0)
        gw.command("Text ALL three", reply=False)
        self.assertEqual(self.sent(gw)["text"], "three")
        gw.stop()
        self.assertIn("Remote command Text refused: rate_limited", gw.output())

    def test_what_is_refused(self):
        gw = self.linked_gateway(extra=self.ON)
        for command in ("Text", "Text ALL", "Text ALL   ", "Text TOOLONGCALL hi", "Text N1@DJ hi", "Text ALL caf\xe9", "Text ALL a\x07b"):
            gw.command(command, reply=False)
        self.assertIsNone(self.sent(gw, timeout=1.5), "the gateway transmitted")
        gw.stop()
        output = gw.output()
        self.assertEqual(output.count("refused: no_text"), 3)
        self.assertEqual(output.count("refused: invalid_destination"), 2)
        self.assertEqual(output.count("refused: invalid_text"), 2)

    # As long as a remote command can be, the whole of it
    def test_longest_text(self):
        gw = self.linked_gateway(extra=self.ON)
        text = "x" * (99 - len("Text ALL "))
        gw.command("Text ALL " + text, reply=False)
        self.assertEqual(self.sent(gw)["text"], text)


class TestKitTest(GatewayTest):
    """The test kit itself."""

    # A port the kit chose is taken before the gateway binds it, here on another address, where
    # only a gateway that binds every interface minds: the kit starts it again with other ports
    def test_gateway_is_started_again_when_a_port_is_taken(self):
        gw = Gateway(BINARY, hosts={"M17-M17": self.refl.port})
        self.gateways.append(gw)
        taken = gw.gateway_port
        holder = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(holder.close)
        holder.bind(("127.0.0.2", taken))
        gw.__enter__()
        self.assertIsNone(gw.proc.poll(), "the gateway isn't running")
        self.assertNotEqual(gw.gateway_port, taken)
        self.assertEqual(gw.command("status"), "m17:disc")
        self.assertEqual(udp_listen_addresses(gw.gateway_port), {"0.0.0.0"})


class MqttQosTest(MqttBase):
    """The quality of service each kind of message is published at, seen by a client that asks for the most."""

    def setUp(self):
        super().setUp()
        self.most = MqttClient(self.broker.port, "m17gw-e2e-qos")
        self.addCleanup(self.most.close)
        self.most.subscribe("m17gw-e2e/#", qos=2)

    def seen(self, topic, timeout=5.0):
        """The quality of service of the next message on the topic."""
        message = self.most.wait_for(lambda t, p, r: t == topic, timeout)
        self.assertIsNotNone(message, f"nothing on {topic}")
        return self.most.qos[topic]

    def test_log_lines_at_most_once(self):
        gw = self.mqtt_gateway(extra={"Log": {"MQTTLevel": 1}})
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertEqual(self.seen("m17gw-e2e/log"), 0)

    def test_status_link_and_answers_at_least_once(self):
        gw = self.mqtt_gateway()
        self.assertEqual(self.seen("m17gw-e2e/json"), 1)
        self.assertEqual(self.seen("m17gw-e2e/response"), 1)
        gw.stop()
        # The subscription to the commands too
        self.assertIn("on_subscribe: 0:1", gw.output())

    def test_state_and_events_at_least_once(self):
        self.mqtt_gateway()
        for topic in ("availability", "state/info", "state/link", "event/link"):
            self.assertEqual(self.seen(f"m17gw-e2e/{topic}"), 1, topic)

    def test_telemetry_and_stream_events_at_most_once(self):
        self.mqtt_gateway(extra={"MQTT": {"Telemetry": 1, "StreamEvents": 1}})
        self.assertEqual(self.seen("m17gw-e2e/telemetry"), 0)
        for fn in range(3):
            self.refl.send(stream_frame("G4KLX", "M17-M17 C", fn, last=(fn == 2)))
        self.assertEqual(self.seen("m17gw-e2e/event/stream"), 0)

    def test_nothing_exactly_once(self):
        gw = self.mqtt_gateway(extra={"Log": {"MQTTLevel": 1}, "MQTT": {"Telemetry": 1}})
        gw.command("Reflector M17-TWO A", reply=False)
        self.assertIsNotNone(self.refl2.accept())
        self.most.pump(2.0)
        self.assertGreater(len(self.most.qos), 6)
        self.assertNotIn(2, self.most.qos.values())

    # A retained message keeps the quality of service it was published at
    def test_retained_state_for_a_late_client(self):
        self.mqtt_gateway()
        late = MqttClient(self.broker.port, "m17gw-e2e-late")
        self.addCleanup(late.close)
        late.subscribe("m17gw-e2e/state/link", "m17gw-e2e/json", qos=2)
        late.pump(1.0)
        self.assertEqual(late.qos, {"m17gw-e2e/state/link": 1, "m17gw-e2e/json": 1})


class MqttRequestTest(MqttBase):
    """[MQTT] CommandTopic: the remote commands as JSON requests on <Name>/<CommandTopic>, each
    answered on <Name>/<CommandTopic>/response."""

    ON = {"MQTT": {"CommandTopic": "request"}}

    def request(self, payload, timeout=5.0, retain=False):
        """Publishes the request, a dict or raw text; the answer."""
        if isinstance(payload, dict):
            payload = json.dumps(payload)
        self.client.publish("m17gw-e2e/request", payload, retain=retain)
        return self.client.wait_json("m17gw-e2e/request/response", "response", timeout=timeout)

    def answers(self, seconds=1.5):
        """Every answer that arrives in the time."""
        self.client.pump(seconds)
        return [json.loads(p)["response"] for t, p, r in self.client.messages if t == "m17gw-e2e/request/response"]

    def test_status_and_host_are_answered(self):
        self.mqtt_gateway(extra=self.ON)
        answer = self.request({"id": "a1", "command": "status"})
        self.assertIsNotNone(answer, "no answer")
        self.assertEqual((answer["id"], answer["result"], answer["reply"], answer["schema"]), ("a1", "accepted", "m17:conn", 1))
        self.assertNotIn("reason", answer)
        self.assertRegex(answer["timestamp"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z$")
        self.client.messages.clear()
        answer = self.request({"id": 7, "command": "host"})
        self.assertEqual((answer["id"], answer["result"], answer["reply"]), (7, "accepted", 'm17:"M17-M17_C"'))

    def test_reflector_is_accepted_and_acted_on(self):
        self.mqtt_gateway(extra=self.ON)
        self.client.messages.clear()
        events = MqttClient(self.broker.port, "m17gw-e2e-events")
        self.addCleanup(events.close)
        events.subscribe("m17gw-e2e/event/link")
        answer = self.request({"id": "go", "command": "Reflector M17-TWO A"})
        self.assertEqual((answer["id"], answer["result"]), ("go", "accepted"))
        self.assertNotIn("reply", answer)
        self.assertIsNotNone(self.refl2.accept())
        event = events.wait_json("m17gw-e2e/event/link", "link", lambda v: v["cause"] == "command")
        self.assertIsNotNone(event)
        self.assertEqual((event["by"], event["reflector"]), ("mqtt", "M17-TWO"))

    def test_unlink_is_accepted(self):
        self.mqtt_gateway(extra=self.ON)
        self.client.messages.clear()
        self.assertEqual(self.request({"id": 1, "command": "Reflector"})["result"], "accepted")
        self.assertIsNotNone(self.state("link", lambda s: s["state"] == "unlinked"))

    def test_without_an_id(self):
        self.mqtt_gateway(extra=self.ON)
        self.client.messages.clear()
        answer = self.request({"command": "status"})
        self.assertEqual(answer["result"], "accepted")
        self.assertNotIn("id", answer)

    # On <Name>/command an unknown reflector unlinks. Here it is refused, and nothing is done.
    def test_unknown_reflector_is_refused_and_the_link_is_left(self):
        gw = self.mqtt_gateway(extra=self.ON)
        self.client.messages.clear()
        answer = self.request({"id": "x", "command": "Reflector M17-XXX A"})
        self.assertEqual((answer["id"], answer["result"], answer["reason"]), ("x", "refused", "unknown_reflector"))
        self.assertEqual(gw.command("status"), "m17:conn")
        self.assertEqual(gw.command("host"), 'm17:"M17-M17_C"')

    def test_invalid_module_is_refused_and_the_link_is_left(self):
        gw = self.mqtt_gateway(extra=self.ON)
        self.client.messages.clear()
        answer = self.request({"id": "x", "command": "Reflector M17-TWO 1"})
        self.assertEqual((answer["result"], answer["reason"]), ("refused", "invalid_module"))
        self.assertEqual(gw.command("host"), 'm17:"M17-M17_C"')

    def test_held_until_the_channel_is_clear(self):
        gw = self.mqtt_gateway(extra={"MQTT": {"CommandTopic": "request"}, "Remote Commands": {"WaitForClear": 1}})
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 60})
        sender.start()
        time.sleep(0.5)
        self.client.messages.clear()
        answer = self.request({"id": "later", "command": "Reflector M17-TWO A"})
        self.assertEqual((answer["id"], answer["result"]), ("later", "held"))
        self.assertIsNotNone(self.state("link", lambda s: s.get("held_command") == "Reflector M17-TWO A", timeout=2.0))
        sender.join()
        self.assertIsNotNone(self.refl2.accept(timeout=4.0))
        # One answer for the request, not a second when it is acted on
        self.assertEqual(self.answers(1.0), [])

    def test_what_is_refused(self):
        gw = self.mqtt_gateway(extra=self.ON)
        cases = [
            ("not json", None, "invalid_json"),
            ("[1, 2]", None, "invalid_json"),
            ({"id": "n", "text": "status"}, "n", "no_command"),
            ({"id": "n", "command": 5}, "n", "no_command"),
            ({"id": "u", "command": "reboot"}, "u", "unknown_command"),
            ({"id": "l", "command": "Reflector M17-TWO A".ljust(100)}, None, None),
            ({"id": "c", "command": "Reflector " + "X" * 95}, "c", "too_long"),
            ({"id": "p", "command": "status", "padding": "X" * 500}, None, "too_long"),
            ({"id": [1], "command": "status"}, None, "invalid_id"),
            ({"id": "i" * 65, "command": "status"}, None, "invalid_id"),
            ({"id": 1.5, "command": "status"}, None, "invalid_id"),
        ]
        for payload, id_, reason in cases:
            self.client.messages.clear()
            answer = self.request(payload)
            self.assertIsNotNone(answer, payload)
            if reason is None:
                # Spaces at the end don't count: the command is 19 bytes
                self.assertEqual(answer["result"], "accepted", payload)
                self.assertIsNotNone(self.refl2.accept())
                continue
            self.assertEqual((answer["result"], answer["reason"], answer.get("id")), ("refused", reason, id_), payload)
        gw.stop()
        self.assertIn("Request over MQTT refused: unknown_command", gw.output())
        self.assertNotIn("reboot", gw.output())
        self.assertNotIn("XXXX", gw.output())

    # Retained, it would come again at every connect: never acted on, also with RetainedCommands=1
    def test_retained_request_is_refused(self):
        self.client.publish("m17gw-e2e/request", json.dumps({"id": "r", "command": "Reflector M17-TWO A"}), retain=True)
        watcher = MqttClient(self.broker.port, "m17gw-e2e-watcher")
        self.addCleanup(watcher.close)
        watcher.subscribe("m17gw-e2e/request/response")
        self.mqtt_gateway(extra={"MQTT": {"CommandTopic": "request", "RetainedCommands": 1}})
        watcher.pump(1.0)
        answers = [json.loads(p)["response"] for t, p, r in watcher.messages]
        self.assertEqual([(a["id"], a["result"], a["reason"]) for a in answers], [("r", "refused", "retained")])
        self.assertIsNone(self.refl2.wait_conn(timeout=1.0), "the retained request was acted on")

    # The Text command, when it is on, is answered like the others
    def test_text_command(self):
        gw = self.mqtt_gateway(extra={"MQTT": {"CommandTopic": "request", "Telemetry": 1},
                                      "Remote Commands": {"Text": 1, "TextInterval": 5}})
        self.client.messages.clear()
        self.assertEqual(self.request({"id": 1, "command": "Text ALL Net at eight"})["result"], "accepted")
        sent = gw.mmdvm.recv_until(is_packet, timeout=3.0)
        self.assertIsNotNone(sent, "nothing sent to RF")
        self.assertEqual(packet_text(sent)["text"], "Net at eight")
        answer = self.request({"id": 2, "command": "Text ALL again"})
        self.assertEqual((answer["id"], answer["result"], answer["reason"]), (2, "refused", "rate_limited"))
        answer = self.request({"id": 3, "command": "Text N1@DJ hi"})
        self.assertEqual((answer["result"], answer["reason"]), ("refused", "invalid_destination"))
        self.assertIsNotNone(self.telemetry(lambda t: t["texts_sent"] == 1))
        self.assertIs(self.state("info")["features"]["text_command"], True)

    def test_text_command_held(self):
        gw = self.mqtt_gateway(extra={"MQTT": {"CommandTopic": "request"}, "Remote Commands": {"Text": 1}})
        sender = threading.Thread(target=gw.mmdvm.transmit, args=("N1ADJ", "ALL"), kwargs={"frames": 50})
        sender.start()
        time.sleep(0.5)
        self.client.messages.clear()
        self.assertEqual(self.request({"id": 1, "command": "Text ALL Net at eight"})["result"], "held")
        self.assertEqual(self.request({"id": 2, "command": "Text ALL another"})["reason"], "busy")
        sender.join()
        self.assertIsNotNone(gw.mmdvm.recv_until(is_packet, timeout=4.0))

    # Without Text=1 it is an unknown command here too
    def test_text_command_off(self):
        gw = self.mqtt_gateway(extra=self.ON)
        self.client.messages.clear()
        answer = self.request({"id": 1, "command": "Text ALL Net at eight"})
        self.assertEqual((answer["result"], answer["reason"]), ("refused", "unknown_command"))
        self.assertIsNone(gw.mmdvm.recv_until(is_packet, timeout=1.0))

    def test_answers_are_not_retained(self):
        self.mqtt_gateway(extra=self.ON)
        self.assertIsNotNone(self.request({"id": 1, "command": "status"}))
        self.assertIsNone(self.retained("m17gw-e2e/request/response", timeout=1.0))

    def test_refused_requests_are_counted(self):
        self.mqtt_gateway(extra={"MQTT": {"CommandTopic": "request", "Telemetry": 1}})
        self.request({"id": 1, "command": "reboot"})
        self.request("not json")
        self.assertIsNotNone(self.telemetry(lambda t: t["commands_refused"] == 2), "the refused requests aren't counted")

    # Off unless named: nothing listens on the topic
    def test_off_by_default(self):
        self.mqtt_gateway()
        self.client.messages.clear()
        self.assertIsNone(self.request({"id": 1, "command": "Reflector M17-TWO A"}, timeout=1.5))
        self.assertIsNone(self.refl2.wait_conn(timeout=0.5))
        self.assertEqual(self.state("info")["features"]["command_topic"], "")

    # <Name>/command is as it was: a Reflector command there gets no answer, on either topic
    def test_the_old_topic_is_unchanged(self):
        self.mqtt_gateway(extra=self.ON)
        self.assertEqual(self.state("info")["features"]["command_topic"], "request")
        self.client.messages.clear()
        self.client.publish("m17gw-e2e/command", "Reflector M17-TWO A")
        self.assertIsNotNone(self.refl2.accept())
        self.client.pump(1.0)
        topics = {t for t, p, r in self.client.messages}
        self.assertNotIn("m17gw-e2e/response", topics)
        self.assertNotIn("m17gw-e2e/request/response", topics)
        self.assertEqual(self.ask("status"), "m17:conn")

    # A name that is taken, or isn't one level, isn't used, and the gateway says so
    def test_unusable_names(self):
        for name in ("command", "state", "a/b", "a+b"):
            gw = self.mqtt_gateway(linked=False, extra={"MQTT": {"CommandTopic": name}})
            self.assertEqual(self.state("info")["features"]["command_topic"], "", name)
            gw.stop()
            self.assertIn(f"[MQTT] CommandTopic={name} isn't used", gw.output())

    def test_needs_remote_commands(self):
        gw = self.gateway(startup="M17-M17_C", mqtt_port=self.broker.port, remote=False, extra=self.ON)
        self.assertIsNotNone(self.refl.accept())
        self.assertIsNone(self.request({"id": 1, "command": "status"}, timeout=1.5))
        gw.stop()
        self.assertIn("[MQTT] CommandTopic=request isn't used", gw.output())


class MqttDiscoveryTest(MqttBase):
    """[MQTT] Discovery=1: retained messages that tell Home Assistant where the gateway's values are.
    Checked against what Home Assistant's MQTT discovery expects, not against Home Assistant itself."""

    ON = {"MQTT": {"Discovery": 1, "Telemetry": 1}}

    def configs(self, prefix="homeassistant", seconds=1.5, retained=True):
        """The discovery messages a client that connects now is sent: {topic: config}. They must be
        retained ones, unless the gateway may be publishing them just now."""
        late = MqttClient(self.broker.port, "m17gw-e2e-ha")
        self.addCleanup(late.close)
        late.subscribe(f"{prefix}/#")
        late.pump(seconds)
        if retained:
            self.assertTrue(all(r for t, p, r in late.messages), "a discovery message isn't retained")
        return {t: json.loads(p) for t, p, r in late.messages}

    def test_off_by_default(self):
        self.mqtt_gateway()
        self.assertEqual(self.configs(), {})
        self.assertIs(self.state("info")["features"]["discovery"], False)

    def test_entities(self):
        self.mqtt_gateway(extra=self.ON)
        configs = self.configs()
        names = sorted(t.split("/", 1)[1] for t in configs)
        self.assertEqual(names, sorted(
            ["binary_sensor/m17gateway_m17gw-e2e/linked/config"] +
            [f"sensor/m17gateway_m17gw-e2e/{n}/config" for n in (
                "link_state", "reflector", "uptime", "link_uptime", "link_attempts", "link_refused", "link_lost",
                "rf_streams", "net_streams", "net_frames", "net_frames_missing")]))
        ids = set()
        for topic, config in configs.items():
            for key in ("name", "unique_id", "state_topic", "value_template", "availability_topic", "device"):
                self.assertIn(key, config, topic)
            self.assertEqual(config["availability_topic"], "m17gw-e2e/availability", topic)
            # One device for them all
            self.assertEqual(config["device"]["identifiers"], ["m17gateway_m17gw-e2e"], topic)
            self.assertEqual(config["device"]["model"], "M17Gateway", topic)
            self.assertTrue(config["unique_id"].startswith("m17gateway_m17gw-e2e_"), topic)
            ids.add(config["unique_id"])
        self.assertEqual(len(ids), len(configs), "the ids aren't unique")
        self.assertIs(self.state("info")["features"]["discovery"], True)

    # Every value is read from a message the gateway really publishes, at a place that is really in it
    def test_values_are_where_the_configs_say(self):
        self.mqtt_gateway(extra=self.ON)
        messages = {
            "m17gw-e2e/state/link": json.loads(self.retained("m17gw-e2e/state/link")),
            "m17gw-e2e/telemetry": {"telemetry": self.telemetry()},
        }
        for topic, config in self.configs().items():
            self.assertIn(config["state_topic"], messages, topic)
            paths = re.findall(r"value_json((?:\.\w+)+)", config["value_template"])
            self.assertTrue(paths, topic)
            for path in paths:
                value = messages[config["state_topic"]]
                for part in path.strip(".").split("."):
                    self.assertIn(part, value, f"{topic}: {path}")
                    value = value[part]

    # Home Assistant's own words for there and gone are the ones on <Name>/availability
    def test_availability_payloads_are_home_assistants_defaults(self):
        gw = self.mqtt_gateway(extra=self.ON)
        self.assertEqual(self.retained("m17gw-e2e/availability"), b"online")
        gw.stop()
        self.assertEqual(self.retained("m17gw-e2e/availability"), b"offline")
        for config in self.configs().values():
            self.assertNotIn("payload_available", config)
            self.assertNotIn("payload_not_available", config)

    def test_no_telemetry_sensors_without_telemetry(self):
        self.mqtt_gateway(extra={"MQTT": {"Discovery": 1, "Telemetry": 0}})
        self.assertEqual(sorted(t.split("/")[-2] for t in self.configs()), ["link_state", "linked", "reflector"])

    def test_another_prefix(self):
        self.mqtt_gateway(extra={"MQTT": {"Discovery": 1, "DiscoveryPrefix": "ha"}})
        self.assertEqual(len(self.configs("ha")), 12)
        self.assertEqual(self.configs("homeassistant", seconds=0.5), {})

    # A name with characters Home Assistant doesn't take in an id
    def test_name_is_made_fit_for_an_id(self):
        gw = self.gateway(mqtt_port=self.broker.port, extra={"MQTT": {"Discovery": 1, "Name": "m17.gw 1"}})
        configs = {}
        deadline = time.monotonic() + 5.0
        while not configs and time.monotonic() < deadline:
            configs = self.configs(seconds=0.5, retained=False)
        self.assertTrue(configs, "no discovery messages")
        for topic, config in configs.items():
            self.assertRegex(topic, r"^homeassistant/\w+/m17gateway_m17_gw_1/\w+/config$")
            self.assertEqual(config["state_topic"].split("/")[0], "m17.gw 1")

    # Again after a broker restart, which forgets them
    def test_again_after_a_broker_restart(self):
        self.mqtt_gateway(extra=self.ON)
        self.assertEqual(len(self.configs()), 12)
        self.broker.restart()
        configs = {}
        deadline = time.monotonic() + 15.0
        while len(configs) < 12 and time.monotonic() < deadline:
            configs = self.configs(seconds=1.0, retained=False)
        self.assertEqual(len(self.configs()), 12)


class SignalTest(GatewayTest):
    # SIGHUP restarts the gateway in the same process, reading the configuration again
    def test_sighup_restarts_and_relinks(self):
        gw = self.linked_gateway()
        gw.proc.send_signal(signal.SIGHUP)
        self.assertIsNotNone(self.refl.wait_conn(timeout=5.0))
        self.assertIsNone(gw.proc.poll())


def main():
    global BINARY, SOURCE_DIR
    if len(sys.argv) < 2:
        sys.stderr.write(__doc__)
        return 2
    BINARY = os.path.abspath(sys.argv[1])
    SOURCE_DIR = os.path.dirname(BINARY)
    unittest.main(argv=[sys.argv[0]] + sys.argv[2:], verbosity=2)


if __name__ == "__main__":
    sys.exit(main())
