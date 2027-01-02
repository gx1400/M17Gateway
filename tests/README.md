# Tests

```
make -C tests          # everything
make -C tests unit     # unit tests of the gateway's classes
make -C tests e2e      # the real M17Gateway binary against a fake reflector and MMDVMHost
```

The unit tests need only a C++11 compiler. The end-to-end tests also need `python3`, with nothing beyond its standard library. They build the gateway with the top-level `Makefile` first, so they test the same binary `make` produces. Neither changes the top-level build: the tests build into `tests/build/`.

## What they cover

The tests pin what the gateway does today. If a change makes one fail, either the change broke something, or it changes that behaviour on purpose, and then the same PR changes the test and says why. A few tests describe behaviour that's arguably a bug, and their comments say so (for example, a PING while linking is ignored).

- **`unit/`:** one file per class.
  - `CM17Utils`: callsign coding, reflector names, the CRC with the specification's test vectors.
  - `CM17LSF`.
  - `CReflectors`: the host files, which file wins, reloading.
  - `CConf`: the sample `M17Gateway.ini`, defaults, comments and quotes.
  - `CM17Network`: the reflector link against a fake reflector on a loopback socket. CONN, ACKN, NACK, PING and PONG, DISC, timeouts, streams and packets.

  `unit/Test.h` is a small harness with no dependencies: `TEST(name)`, `CHECK(cond)` and `CHECK_EQ(actual, expected)`. Run one group with `tests/build/unit-tests <part of a name>`.
- **`e2e/`:** the gateway as a user sees it.
  - linking at startup;
  - the remote commands (`Reflector`, `status`, `host`);
  - RF voice and packets both ways;
  - legacy-reflector detection;
  - `ECHO`, `INFO` and the voice prompts;
  - RF link and `UNLINK` commands, `RFDrop`;
  - `Revert`/`HangTime`;
  - SIGHUP and SIGTERM;
  - MQTT, with a real `mosquitto` broker the tests start on a free port: the link and status messages on `<Name>/json`, log lines on `<Name>/log`, and the remote commands on `<Name>/command` answered on `<Name>/response`. These are skipped when `mosquitto` isn't installed (`apt install mosquitto`); set `E2E_REQUIRE_MQTT=1` to fail instead, as CI does. The tests of `[MQTT] TLS` also need the `openssl` command, to make the broker's certificate, and are skipped without it in the same way. Every other test runs with no `[MQTT]` section, so with MQTT off. To test a gateway built with `make MQTT=0`, build the unit tests with `MQTT=0` too and set `E2E_NO_MQTT=1` for the end-to-end tests: the MQTT tests are skipped and one more checks the build says it has no MQTT.

  `e2e/fakes.py` has the fake reflector, the fake MMDVMHost and the frame formats. Run one test with `python3 tests/e2e/run.py ./M17Gateway -k echo`. Set `E2E_SHOW_LOG=1` to see the gateway's output for every test; a failing test shows it anyway.

To test a cross-compiled build under emulation, pass `RUN=qemu-arm` to the unit tests (`make -C tests unit CXX=arm-linux-gnueabihf-g++ RUN=qemu-arm`) and set `E2E_EXEC=qemu-arm` for the end-to-end tests. The release workflow does this for arm64 and armhf.

Everything runs on 127.0.0.1 with free ports chosen at run time, so tests don't need root or a network.
