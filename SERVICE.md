# Satellite service configuration

The firmware uses https://orbital-frames.pages.dev/ by default. No separate installation preset is required. The data gateway accepts GET requests for the catalog, public alerts and the predefined SPK bundles. It has no public administration route. The client checks the server name and TLS chain, with public ISRG, Google Trust Services and SSL.com anchors for certificate rotation. The client does not follow redirects. A different trust chain requires a reviewed root update and a rebuild. Do not disable certificate validation.

## Imagery credits

The [source credits and usage guidance](THIRD_PARTY_NOTICES.md#satellite-imagery) in this project and the **Settings → About** credits describe the default feed. If you distribute a build with a different feed, verify its terms and update the credits for its imagery and alerts.

## Optional preset

Run `python3 tools/service_preset.py /path/outside/the/project/service.private.bin` and enter the HTTPS origin at the hidden prompt. The script creates a new 4 KiB file. It does not contact the network or write to a board. This file contains a readable host name. Never include it in a public archive or commit.

The standalone partition table reserves a data partition named `service` at 0x810000. Provision the preset there only with this standalone layout and only as part of a dedicated device installation. The record starts with GM01 followed by a null-terminated HTTPS origin ending in a slash. Wi-Fi credentials do not belong in this partition.

A manually configured origin takes precedence. Factory reset removes the manual override. The installation preset remains available on the next boot. Without either override the built-in public address is used.

## Required responses

| Request at the selected origin | Expected response |
| --- | --- |
| `GET /?action=satellites` | JSON with a satellites array, notifications, detected_tz and user_region. Up to 15 views with stable IDs, names and dimensions. |
| `GET /?action=spk&sat=<id>` | SPK1 bundle with a Content-Length header, optional ETag and support for If-None-Match. Return HTTP 304 only for an unchanged bundle. |
| `GET /?action=notifications` | JSON with a notifications array for the optional notification refresh path. The initial catalog also contains alerts. |

An SPK1 bundle has a 528-byte header with magic, dimensions, frame count, flags, a 256-entry RGB565 palette and a CRC32 of the following bytes. Each of up to 25 frames contains a little-endian compressed length and a raw DEFLATE payload for 480 × 480 indices. Later planes are differences from the previous plane modulo 256. The implementation in `src/spk.cpp` is the reference decoder. Use the same verified service for the catalog and its bundles.
