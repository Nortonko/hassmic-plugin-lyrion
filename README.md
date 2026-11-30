# Lyrion Music Server player for hassmic

A [hassmic](https://github.com/Gamer92000/echo-dot-assist) plugin that makes an Amazon Echo a player of
[Lyrion Music Server](https://lyrion.org) (formerly Logitech Media Server / Squeezebox Server), the way
Squeezelite is one. Lyrion lists the Echo among its players, plays to it, groups it with your other players
(synchronised playback), and sets its volume, and the Echo's own controls work back the other way.

- **Found by itself.** The plugin searches the network for Lyrion (the Squeezebox discovery on UDP 3483) and
  proposes the server it finds on its card; take it there. You can also enter the server's address yourself.
- **Formats:** FLAC, MP3 and PCM (WAV/AIFF), up to 48 kHz. Lyrion transcodes everything else (AAC, Ogg, Opus,
  …) to one of these by itself, as for any Squeezelite.
- **Gapless**, also across tracks of different sample rates (a short gap there while the Echo's stream reopens).
- **Synchronised** with other players of a Lyrion group: it reports its play position with timestamps
  (`AccuratePlayPoints`) and starts at the time Lyrion gives it.
- **Volume both ways.** Lyrion's volume slider sets the Echo's volume (SqueezePlay's curve), and the Echo's volume
  buttons and "Alexa, volume …" set Lyrion's. Lyrion's fades and mute are applied to the stream only.
- **Buttons and voice:** the action button pauses and resumes, and hassmic's play/pause/stop/next/previous (Home
  Assistant's media player, voice commands) go to Lyrion as commands, so the whole group follows.
- **Internet radio** that Lyrion hands to the player directly (ICY streams): the plugin connects to the station
  itself, and the station's current title shows on the plugin's card and in Lyrion.
- **The name** you give the player in Lyrion is kept on the Echo; its model shows as "<Echo model> (hassmic)".

## Install

hassmic's plugins are in its beta releases for now.

1. On the Echo's settings page: switch on **Plugins** and, on the Plugins page, **community plugins**.
2. Install it: **Browse plugins** (once it is listed in the plugin index), or **Install from file…** with
   `lyrion-<version>.hmp` from this repository's [Releases](../../releases). The Echo shows what the plugin may do
   and waits for its action button: press it.
3. On the plugin's card, take the proposed server (or enter Lyrion's address), and the Echo appears in Lyrion's
   player list.

### Settings

| Setting | |
|---|---|
| **Server** | Lyrion's address (IP or name). Proposed by the search; the plugin connects only to this host. |
| **Web port** | Lyrion's web/JSON-RPC port, if it is not 9000. |
| **Log every message** | Writes every SlimProto message into the Echo's log, for debugging. Off by default. |

### What it may do (its capabilities)

| Capability | Why |
|---|---|
| `net.server` – the server's TCP 3483, 9000 and the web port | SlimProto (the player link and the streams Lyrion serves), and JSON-RPC for volume and the buttons |
| `net.discover` – UDP 3483, broadcast | to find Lyrion on the network |
| `net.internet` – TCP, any port | internet radio streams Lyrion tells the player to fetch directly |
| `audio.music`, `audio.volume` | to play, and to follow and set the Echo's volume |
| `storage` | the player's name set in Lyrion |

It uses 16 MB of memory at most and two threads (the protocol loop and the decoder).

## Build and test

This repository started from [hassmic-plugin-template](https://github.com/Gamer92000/hassmic-plugin-template); its
README explains the build, the release workflow, the signing key and the plugin index in full.

```sh
make                 # build/lyrion-<version>.hmp: the ARM program (zig), checked, packed and signed with your key
make test            # the volume curve's unit test, and test.py in hassmic's PC build (HASSMIC=../echo-dot-assist)
make arm-smoke       # the ARM program under qemu-arm against a stand-in broker
make release-test    # the release's packing with a throwaway key, and the workflows read as data
```

`test.py` plays a stand-in Lyrion (discovery, SlimProto, JSON-RPC, an HTTP stream server and an internet station
on another host) and checks: the proposal, HELO, renaming, volume both ways and fades, PCM then FLAC gapless, FLAC
from the middle of a file, 48 kHz, an ICY station with its title, sync start at a given time, pause/resume/stop from
Lyrion and from the button, and the link's end. It has also been run against a real Lyrion 9.

| | |
|---|---|
| `src/main.c` | the plugin: SlimProto, discovery, JSON-RPC, HTTP streams, output and timing |
| `src/volume.h` | Lyrion/SqueezePlay's volume curve; `tests/volume_test.c` its test |
| `src/dr_flac.h`, `src/minimp3.h` | the decoders (third-party, below) |
| `sdk/` | hassmic's SDK, copied by `make sync`: never edited here |

## Releases

A tag `v<version>` (the manifest's `version`) makes the release on GitHub Actions: built, signed with the author
key, attested and published as `lyrion-<version>.hmp`. The key's fingerprint, which an Echo shows for a package
installed from a file: *published with the first release*.

## Licence

The plugin is under the **0BSD** licence (`LICENSE`). Its third-party parts:

- `src/dr_flac.h` – [dr_libs](https://github.com/mackron/dr_libs) by David Reid, public domain or MIT-0.
- `src/minimp3.h` – [minimp3](https://github.com/lieff/minimp3) by lieff, CC0.
- `sdk/` – hassmic's SDK, MIT (`sdk/LICENSE`); its notice is packed into the package's licence.

Lyrion Music Server, Squeezebox and Squeezelite are the names of their own projects; this plugin only speaks
their protocol.
