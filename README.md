# lincstation_leds

Daemon to set the Lincstation N2 LEDs on Linux other than Unraid

The Lincstation N2 is a fine all-flash NAS. It uses mostly standard PC
hardware, which means you can run your own OS on top of it instead of
proprietary ones like QNAP's QuTS Hero or Synology's whatever (if you weren't
deterred by Synology's abbhorent moves to force you to buy their marked-up
hard drives).

I installed Alpine Linux on mine. Unfortunately, if you do not use the
supplied freemium Unraid software, the LEDs will blink continuously, which is
particularly annoying in my case because they are in my peripheral vision.

Lincstation supplies a closed-source daemon with its Unraid distribution on a
USB stick (I removed mine), apparently written in Go but quite inefficient
because it makes the necessary I2C/SMBus calls to the LEDs by forking to the
i2c-tools utility `i2cset`. Github user ffalt reverse-engineered the protocol
in [this gist](https://gist.github.com/ffalt/984aa3644a90d4230eaf5b129aaf1eeb).

I asked the Anthropic Claude Sonnet 4 LLM to help me write a daemon written in
C to manage the LEDs:
<https://claude.ai/public/artifacts/cc0feaf6-524f-431b-b1e8-505ad07f75f3>

Claude did a surprisingly decent job of writing the boilerplate, you can see
in the Git history the changes I did to make it work properly, including
subtle bugs around handling rollover or incorrectly thinking disk I/O
utilization is 100% when no disk writes occurred.

I have only tested this on Alpine Linux but there is no reason it shouldn't
work on other flavors of Linux (you may need to make changes for systemd,
though).

At startup the daemon turns off the LED controller's own blink settings, so
the LEDs only show activity:

- Disk LEDs are white when the disk is active and red when it has averaged 70%
  utilization or more over a second.
- The network LED is white when any physical network interface has traffic.
  Loopback, bridges, veth, macvlan and VPN interfaces are ignored.
- When a network card gets hot, the network LED flashes red instead of white,
  and above a higher limit it stays red. The limits depend on the link speed;
  see [Configuration](#configuration).

To build, simply run `make`. You will need to have the packages `i2c-tools`
and `i2c-tools-dev` (and optionally `i2c-tools-doc`) installed.

## Configuration

The daemon reads `/etc/lincstation_leds.conf` when it starts; restart the
service after changing it. The packages install a copy with every setting
commented out, and keep your changes on upgrade.

It sets the network card temperature limits, in °C, for each link speed:

```ini
[1G]
network_temp_warning = 60
network_temp_critical = 100

[10G]
network_temp_warning = 90
network_temp_critical = 100
```

These are the defaults, and they are provisional (see issue #5). Over
`network_temp_warning` the network LED flashes red instead of white for
traffic; over `network_temp_critical` it stays red. The critical limit is
the same at every speed: the card's firmware shuts the link down at 108 °C
and brings it back at 80 °C. Each level clears 2 °C
below its limit. The temperature is the highest of the card's sensors, read
every 5 seconds.

A section such as `[100M]`, `[2.5G]` or `[10G]` sets the limits for that
speed and the faster ones up to the next section, so with the defaults 2.5G
and 5G links use the 1G limits. Below the lowest speed, there are no limits.
A section replaces the default limits for its speed only; one with a missing
or invalid value is ignored, with an error in the log. Interfaces without a
temperature sensor just show traffic.

## Installing a prebuilt package

Prebuilt `.deb` (Debian/Ubuntu), `.rpm` (Fedora/RHEL/Rocky/Alma), and `.apk`
(Alpine) packages are built by CI for every tagged release, each installing
a systemd unit (deb/rpm) or OpenRC init script (apk) plus the udev/mdev rules
needed to grant a dedicated `lincstation-leds` system user access to the I2C
device. See the [Releases](https://github.com/jchonig/lincstation_leds/releases)
page for individual package downloads, or
**[jchonig.github.io/lincstation_leds](https://jchonig.github.io/lincstation_leds/)**
for the hosted APT/YUM/APK repositories with copy-pasteable
`apt install` / `dnf install` / `apk add` setup instructions per distro.

## Development

Contributors should run `make install-hooks` once after cloning — this wires
up a pre-commit hook (`make test`) that catches build breakage before it's
committed. `make test` alone is fast and needs no Docker. It runs the unit
tests in `tests/test_leds.c` against a fake LED controller; the full per-distro
package build/install checks (`make package-test-deb`, `-rpm`, `-apk`) need
Docker/root and the target distro's package manager, and are what CI runs on
every push and PR.

[Renovate](https://docs.renovatebot.com) (`renovate.json`) opens pull
requests for the GitHub Actions, pinned by digest, and for the nfpm
version in `contrib/scripts/install-nfpm.sh`. The `rockylinux:9` and
`alpine:latest` test containers are left alone: they deliberately track
those releases.

## Release signing setup (maintainers only)

Before `.github/workflows/release.yml` can publish the signed APT/YUM/APK
repositories to GitHub Pages, two repo secrets need to exist:
`GPG_SIGNING_KEY` and `ALPINE_SIGNING_KEY`. These are the trust root that
everyone installing from the published repos relies on, so generate them
yourself, on your own machine — don't generate a code-signing key in CI or
hand it to a third party to generate for you, even momentarily.

### GPG key (signs the APT and YUM repos)

Use a distinct UID (via a comment) rather than your everyday
`Jeffrey C Honig <jch@honig.net>` identity — you don't want your personal
GPG key (the one used for e.g. git commit signing) sitting in a GitHub
Actions secret, reachable by every workflow run and every third-party
Action they pull in. Keeping this key purpose-built and separate means a
compromise here only costs you package-signing trust for this repo, not
your real identity:

```sh
UID_="Jeffrey C Honig (lincstation_leds CI signing) <jch@honig.net>"
gpg --batch --pinentry-mode loopback --passphrase '' \
    --quick-generate-key "$UID_" default default never

gpg --export-secret-keys --armor "$UID_" \
    | gh secret set GPG_SIGNING_KEY --repo jchonig/lincstation_leds
```

A GitHub secret can't be read back, so keep a copy of the private key,
public key and revocation certificate in OpenBao at
`gpg/repo/lincstation_leds` as well.

(If a key under that exact UID already exists, `--quick-generate-key` will
refuse with "a key ... already exists" — that's gpg protecting you from
silently reusing an existing identity's key. Check `gpg --list-secret-keys`
first if you're unsure.)

Generated without a passphrase on purpose: this key only ever runs
unattended in CI, and the GitHub secret itself is the protection boundary
(anyone who can read repo secrets could read a passphrase stored alongside
it too, so a passphrase adds no real protection here). The release workflow
derives the key's fingerprint at sign time — no separate fingerprint secret
needed.

### Alpine (abuild) key (signs the APK repo)

Alpine's `apk index` signing scheme is just a plain RSA keypair — nothing
Alpine-specific about the key itself, only about how `abuild-sign` embeds
the signature into `APKINDEX.tar.gz`. `abuild-keygen` (part of Alpine's
`alpine-sdk`) is the usual way to generate one, but it isn't available
outside Alpine; `openssl`, which is, produces an equivalent key directly:

```sh
openssl genrsa -out lincstation_leds.rsa 4096
gh secret set ALPINE_SIGNING_KEY --repo jchonig/lincstation_leds \
    < lincstation_leds.rsa
```

Store the key in OpenBao (`gpg/repo/lincstation_leds`) and check the
stored copy against the file before deleting it:

```sh
rm lincstation_leds.rsa
```

(If you do have `abuild-keygen` available — e.g. inside an Alpine
container — `abuild-keygen -a -n lincstation_leds` works too and produces
the same kind of key at `~/.abuild/lincstation_leds.rsa`.)

You don't need to generate or upload the public half yourself either way;
`release.yml` derives it from the private key at publish time
(`openssl rsa -pubout`) and republishes it under the deployed `apk/` tree
for users to drop into `/etc/apk/keys/`.

Before the first release, also enable GitHub Pages for this repo: **Settings →
Pages → Build and deployment → Source: Deploy from a branch → Branch:
`gh-pages`**. `peaceiris/actions-gh-pages` creates and pushes the `gh-pages`
branch itself on first run, but it won't flip the Pages setting on for
you — that branch has to exist *before* you can select it in the UI, so
this is a one-time step to do *after* the first successful `release.yml`
run (which creates the branch) but before you consider the repos actually
published/reachable.

Once both secrets exist, push a `v*` tag to trigger a real release.

You can activate debug output on stdout by calling:

```sh
env LEDS_DEBUG=true lincstation_leds
```

By default, it checks for activity every 200 ms, so a short burst of I/O shows
as a brief flash. You can change this with `ACTIVITY_SAMPLE_INTERVAL` in the
code. The daemon pauses for 50 ms after each LED command, because the
controller drops commands sent back to back, and an update can take up to four
commands, so intervals shorter than 200 ms can't always be met. Disks in the
same RAID or ZFS pool usually flash together because writes go to all of them.
