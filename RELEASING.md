# Releasing M17Gateway

Releases use [semantic versions](https://semver.org), tagged `vMAJOR.MINOR.PATCH`:

- **PATCH** for fixes that don't change how the gateway is configured or used.
- **MINOR** for new features, settings or commands. Existing ones keep working as before.
- **MAJOR** when an existing setting, command, reply, message or file format changes in a way that needs users or other programs to change. Avoid this.
- A pre-release such as `v1.1.0-rc.1` is published as a GitHub pre-release.

The program's own version string in `Version.h` (a date, as in G4KLX's other programs) is separate and unchanged by releases. It's what the log and `-v` print, and what existing tools read. The `VERSION` file in each release archive ties the two together, with the commit.

## Making a release

Run the **Tag** workflow (Actions → Tag → Run workflow):

- **bump:** `patch`, `minor` or `major`, raised from the newest `vX.Y.Z` tag;
- **version:** or an exact version instead. The first release needs one, for example `v1.0.0`;
- **branch:** the branch whose current commit is released, `main` by default.

It runs the **Release** workflow, which:
1. builds the gateway with the top-level `Makefile` on Debian bookworm and on Debian trixie, each for amd64, arm64 and armhf, plain and with gpsd: 12 archives;
2. runs the unit and end-to-end tests on every build, under qemu for the ARM ones;
3. packages each build with the sample configuration, the voice prompts, the host file script and the systemd unit;
4. then tags the commit;
5. and publishes the release with `SHA256SUMS`, build provenance attestations and generated notes.

If anything fails, no tag is made.

Pushing a `vX.Y.Z` tag by hand also runs the Release workflow for that tag. Running **Release** by hand with an existing tag rebuilds its files. A pull request that changes the release build (`ci/`, `release.yml` or the `Makefile`) runs every build and test without publishing anything.

The first release is `v1.0.0`: the gateway has been in use for years, and its settings, commands and replies are what the version number now promises to keep.

## Which Debian release

Each binary is built with a Debian release's own compiler and libraries, and runs on that release and later ones that still have the same libraries:
- A **bookworm** build needs glibc 2.34 or newer. It runs on bookworm and trixie (Pi-Star 4.3, Raspberry Pi OS 12 and 13).
- A **trixie** build needs glibc 2.38 or newer, and bookworm has 2.36, so it doesn't run on bookworm.
- A **gpsd** build also needs its release's libgps: `libgps.so.28` on bookworm, `libgps.so.30` on trixie. So a bookworm gpsd build doesn't run on trixie (current WPSD). Use the trixie one there.
- **Every** build is made with MQTT and needs libmosquitto (`libmosquitto1` on both releases), whether or not MQTT is used. There is no release build without it: someone who can't install the library builds from source with `make MQTT=0`.

Each archive's `VERSION` file lists the glibc and libraries its binary needs.

## Building the same archive locally

On Debian bookworm or trixie (the archive is named for the one it's built on):

```
ci/deps.sh armhf                          # toolchain for the target: amd64, arm64 or armhf
ci/build.sh v1.0.0 armhf gpsd dist        # build, test and package into dist/
```

`SKIP_TESTS=1` packages without running the tests.
