# Cappy

A pocket voice-capture puck with a pixel capybara face. Press the button, say the thought, press again. Cappy uploads the clip in the background, a Cloudflare Worker transcribes it with Whisper, and the text lands in your inbox. The subject is the first few words; the body is the full transcript.

Built on a Waveshare ESP32-S3-ePaper-1.54 (V2) with a LiPo, clipped to a belt reel.

## How it behaves

- **Idle:** deep sleep with the home screen held on the e-paper. Screen and mic power are cut; LED off.
- **Gear button:** RECORDING (green LED blinks) until the next press, 45 s cap, then a happy CAPTURED face and straight back to home while the upload runs in the background (one LED blip a second). Press gear again mid-upload to start another capture; it queues.
- **Sent:** one green flash. **Failed:** two slow blinks, and the clip is saved to flash ("N queued" by the up-arrow). Queued clips retry on the next capture or a quick tap of the power button. Up to 3 are kept; E97 means the store was full.
- **Power button:** hold ~1.2 s to power off (on battery). Quick tap = retry queued clips.
- Top bar: Wi-Fi arcs (last known signal, empty fan = none yet) and battery (LiPo curve).

## Layout

| Path | What |
|---|---|
| `firmware/capture/` | Arduino sketch. `capture.ino` is the whole app. |
| `firmware/capture/secrets.example.h` | Copy to `secrets.h` (gitignored) with your Wi-Fi, Worker URL and token. |
| `firmware/capture/partitions.csv` | 3 MB app + ~5 MB raw "clips" store for unsent captures. |
| `firmware/capture/src/` | Trimmed Waveshare/Espressif audio codec components (their licenses inside). |
| `firmware/capture/patched-vendor-files/` | Two small patches needed to build the vendored code on the current esp32 core. |
| `endpoint/` | The Cloudflare Worker: auth by `X-Token`, replies at once, transcribes with `@cf/openai/whisper` and emails via the Email Service binding. |
| `art/` | Bitmap generator and screen previews. The reference illustration the capybara was traced from is not included. |

## Build

Arduino IDE 2.x, esp32 core 3.x, GxEPD2 library.

- Board: ESP32S3 Dev Module
- Flash Size: 8MB, Partition Scheme: Huge APP (the sketch's `partitions.csv` overrides the table), PSRAM: OPI PSRAM, USB CDC On Boot: Enabled

Download mode: unplug the battery, unplug USB for 10 s, hold the gear (BOOT) button while plugging USB straight into the computer (no hub), hold 3 s, release, upload.

## Endpoint

```
cd endpoint
wrangler deploy
wrangler secret put TOKEN
```
Needs Workers AI, and Email Routing on a domain you own with the destination address verified. Fill in the vars in `wrangler.jsonc`.
