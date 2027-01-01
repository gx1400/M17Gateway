# M17Gateway and m17-gateway: feature parity

**Status:** proposal. Nothing here is implemented yet.

## Problem

The M17 Project has two gateways, and they are maintained by the same people:

- **M17Gateway** (this repo, C++, GPL-2.0) is the reflector side of an MMDVM hotspot. The M17 Project's MMDVMHost fork drives the modem and passes M17 traffic to it over local UDP. WPSD and Pi-Star use it.
- **m17-gateway** ([jancona/m17](https://github.com/jancona/m17), Go, Apache-2.0) drives the modem itself (MMDVM, CC1200, SX1255) and links to the reflector in the same process.

Each one has behaviour the other lacks. An operator or a dashboard that moves between the two meets different answers, different link states and different failure handling. m17-gateway's MQTT commands already use M17Gateway's syntax and replies on purpose, so one controller can drive either program. This document lists what M17Gateway needs for the rest of its behaviour to match.

## Goal

An M17Gateway hotspot behaves like an m17-gateway one wherever the two overlap: linking, link recovery, spoken and text replies, and MQTT status and control.

## Non-goals

- **Radio-side features.** In an MMDVM hotspot these belong to MMDVMHost: modem drivers, duplex repeat, packet timing (`RXHoldoff`, `PacketGap`), and M17 stream and packet events with bit error rates. MMDVMHost already publishes the stream events.
- **Features only M17Gateway has.** These stay as they are, and taking them the other way is m17-gateway's business:
  - linking and unlinking from the radio (`M17-XXX C`, `UNLINK`);
  - `Revert` and `HangTime`;
  - re-reading the config on SIGHUP;
  - APRS with a gpsd position;
  - `RFDrop`;
  - voice prompts in several languages.
- **A new control interface.** The UDP remote commands and their MQTT form stay exactly as they are.

## Baseline

The `mqtt` branch (`9ac8ec2`), not `main`. It already adds:

- `status` and a retained `link` message on `<Name>/json`, in the format G4KLX's gateway programs use, with the `failed` and `rejected` reasons (`schema.json`);
- log lines on `<Name>/log` (`[Log] MQTTLevel`);
- the remote commands on `<Name>/command`, answered on `<Name>/response` through the same `processCommand` as UDP port 6076;
- APRS through the APRS Gateway over MQTT.

The m17-gateway references below are to jancona/m17 at [`d33d721`](https://github.com/jancona/m17/tree/d33d721dc13789663a3eb06ddb828957de8f4c43) (v0.12.5).

## Requirements

The numbered requirements bind. Names, keys and payloads are suggestions.

### Link control

1. **A link change waits for a clear channel.** A remote link, relink or unlink asked for while a local radio is transmitting, a reflector stream is being relayed, or the gateway is speaking is held until the channel is clear. If another request arrives while one is held, the newer one replaces it.
   - Today, `processCommand` ([M17Gateway.cpp#L494](https://github.com/M17-Project/M17Gateway/blob/9ac8ec274ddebc95db645d920981bfdad973b3e3/M17Gateway.cpp#L494)) acts at once and can cut a call off.
   - m17-gateway: `requestLink` and `busy` ([linkctl.go#L63-L109](https://github.com/jancona/m17/blob/d33d721dc13789663a3eb06ddb828957de8f4c43/cmd/m17-gateway/linkctl.go#L63-L109)).
2. **A retained command is ignored, with a warning.** Otherwise a `Reflector …` left retained on the broker is acted on again at every reconnect.
   - Messages over a fixed size (m17-gateway: 4096 bytes) are dropped.
   - m17-gateway: `deliver` ([publisher.go#L234-L242](https://github.com/jancona/m17/blob/d33d721dc13789663a3eb06ddb828957de8f4c43/mqttstatus/publisher.go#L234-L242)).
3. **A refused command subscription is logged as a warning.** It is resubscribed on every reconnect, which the branch already does.

### Reflector link

4. **A PING while linking counts as the ACKN.** A reflector PINGs only clients it has added, so a PING proves the CONN was accepted.
   - Today, `CM17Network` ignores a PING unless it is linked ([M17Network.cpp#L203-L209](https://github.com/M17-Project/M17Gateway/blob/9ac8ec274ddebc95db645d920981bfdad973b3e3/M17Network.cpp#L203-L209)). When the ACKN is lost, the gateway shows "linking" while the reflector PINGs it, until the 60-second timeout fails the link and it starts again.
   - The CONN is not re-sent in answer to a PING, because mrefd refuses a repeated CONN from a client it already has (NACK), and a NACK is final.
   - m17-gateway: [inet/client.go#L469-L480](https://github.com/jancona/m17/blob/d33d721dc13789663a3eb06ddb828957de8f4c43/inet/client.go#L469-L480), merged as jancona/m17#67.
5. **The gateway relinks after the reflector sends DISC.** The spec says a reflector sending DISC can be assumed to be going down for maintenance, and that the client may reconnect after a suitable time.
   - Today, a DISC leaves M17Gateway unlinked for good ("Disconnected by the reflector, and not retrying", [M17Gateway.cpp#L626](https://github.com/M17-Project/M17Gateway/blob/9ac8ec274ddebc95db645d920981bfdad973b3e3/M17Gateway.cpp#L626)).
   - m17-gateway relinks with its unanswered-CONN backoff ([inet/client.go#L458-L468](https://github.com/jancona/m17/blob/d33d721dc13789663a3eb06ddb828957de8f4c43/inet/client.go#L458-L468)).

### Spoken announcements

6. **The voice says what happened to the link**, not only linked or unlinked. `CVoice` has `linkedTo` and `unlinked` today ([Voice.cpp#L145](https://github.com/M17-Project/M17Gateway/blob/9ac8ec274ddebc95db645d920981bfdad973b3e3/Voice.cpp#L145), [#L209](https://github.com/M17-Project/M17Gateway/blob/9ac8ec274ddebc95db645d920981bfdad973b3e3/Voice.cpp#L209)). m17-gateway also says:
   - "was disconnected from" when the link is lost;
   - "is linking to" when the reflector hasn't answered after about 35 seconds (or longer after a link that went silent);
   - "the link request was refused by" after a NACK.

   New phrases need new recorded clips in every language. A language without a clip falls back to the nearest existing prompt.
7. **Voice output is scheduled like m17-gateway's:**
   - it waits for a clear channel;
   - only the latest link change is spoken;
   - echoes and prompts play one at a time;
   - reflector voice is held back while one plays.

### Radio commands

8. **`INFO` sent as a text message gets a text reply** with the link state, for example `N1ADJ G is linked to M17-M17 C`, `… is not linked; trying to link to M17-M17 C`, `… M17-M17 C refused the link` or `… is not linked to a reflector`.
   - Today, the packet path answers only `ECHO` ([M17Gateway.cpp#L860](https://github.com/M17-Project/M17Gateway/blob/9ac8ec274ddebc95db645d920981bfdad973b3e3/M17Gateway.cpp#L860)).
   - m17-gateway: `infoPacket` and `infoText` ([gateway.go#L943](https://github.com/jancona/m17/blob/d33d721dc13789663a3eb06ddb828957de8f4c43/cmd/m17-gateway/gateway.go#L943), [linkstatus.go#L160](https://github.com/jancona/m17/blob/d33d721dc13789663a3eb06ddb828957de8f4c43/cmd/m17-gateway/linkstatus.go#L160)).
9. **The spoken `INFO` reply covers "linking" and "refused"** as well as linked and unlinked.
10. **`/ECHO`, `#ECHO`, `/INFO` and `#INFO` are commands too.** The bare `ECHO` and `INFO` stay commands here, as they are today. (m17-gateway sends the bare forms on to the reflector; see the open questions.)

### Status

11. **The current state is published retained on its own topics,** `<Name>/state/link` and `<Name>/state/status`, and republished on every reconnect. A dashboard that connects late then gets the state at once.
    - The branch retains only `link` on `<Name>/json`, and one retained message per topic limits that to one kind of state.
    - m17-gateway: `Publisher.State` ([publisher.go#L349-L353](https://github.com/jancona/m17/blob/d33d721dc13789663a3eb06ddb828957de8f4c43/mqttstatus/publisher.go#L349-L353)).

### Configuration and tests

12. **`-check-config` validates the INI and exits.** It prints one problem per line and exits 1 on errors. Unknown sections and keys are warnings only.
    - m17-gateway: [checkconfig.go](https://github.com/jancona/m17/blob/d33d721dc13789663a3eb06ddb828957de8f4c43/cmd/m17-gateway/checkconfig.go).
13. **Each change comes with tests** that run in CI without hardware:
    - the link state machine;
    - command parsing and replies;
    - a fake reflector that behaves like urfd (ACKNs a repeated CONN);
    - a fake reflector that behaves like mrefd (NACKs a repeated CONN).

    Today, CI only checks the build.

## Already the same

- A second host file that wins over the first (`HostsFile2`, m17-gateway's `OverrideHostFile`). M17Gateway also reloads both every `ReloadTime` minutes, which m17-gateway doesn't.
- A PARROT probe for legacy reflectors, and packet echo.
- No retry after a NACK.
- A lost link (no PINGs) relinks.
- An unknown reflector or a bad module drops the current link.
- `link` reasons `shutdown` and `rejected`.
- The "is stopping" status goes out before MQTT closes.
- The remote command syntax and replies (`Reflector`, `status`, `host`).

## Phases

One pull request each, in this order:

1. Merge `mqtt` into `main` (everything under *Status* needs it).
2. Requirement 4 (PING while linking), with the fake-reflector test harness from requirement 13.
3. Requirement 5 (relink after DISC).
4. Requirements 2 and 3 (retained and refused command subscriptions).
5. Requirement 1 (clear-channel hold).
6. Requirement 11 (state topics).
7. Requirements 8 and 9 (`INFO` replies).
8. Requirements 6 and 7 (announcements), once the new clips are recorded.
9. Requirement 10 (command prefixes), once the open question is settled.
10. Requirement 12 (`-check-config`).

## Open questions

1. **Bare `ECHO` and `INFO`.** M17Gateway treats them as commands and m17-gateway forwards them to the reflector. Should the two programs agree? If so, on which behaviour? Changing either one changes what existing users' radios do.
2. **Reconnect backoff after DISC.** m17-gateway reuses its unanswered-CONN backoff. Should M17Gateway use the same schedule, or the fixed interval it already uses after a failed link?
3. **New voice clips.** Who records "was disconnected from", "is linking to" and "was refused by" for the languages other than English?
