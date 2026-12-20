# GeoMap

Turn a Waveshare ESP32-S3-Touch-AMOLED-2.16 into a small time-lapse display for Earth and the Sun. Pick a satellite view, zoom into a weather system or leave a sequence playing on your desk.

<p align="center">
  <img src="docs/images/earth.webp" width="31%" alt="Earth East with clouds over the Atlantic, a clock and a settings gear">
  <img src="docs/images/satellite.png" width="31%" alt="Satellite settings with Fast playback selected and a 20-frame time lapse">
  <img src="docs/images/sun.webp" width="31%" alt="Animated view of the Sun in the He304 channel">
</p>

*Emulator captures with GOES-19 imagery from the [NOAA/NESDIS Center for Satellite Applications and Research (STAR)](https://www.star.nesdis.noaa.gov/GOES/index.php). GeoColor by CIRA/NOAA.*

<details>
<summary><strong>Watch the 26-second walkthrough here</strong></summary>

![GeoMap walkthrough showing how to zoom, adjust playback speed and switch from Earth to the Sun](docs/images/walkthrough.webp)

Drag up to zoom in and down to zoom out. Tap the map, open the gear and select **Satellite**. Pick a speed, then tap **Choose satellite**. Select **Sun (He304)** and tap the check mark.

</details>

[Download the video (MP4, 3 MB)](https://github.com/BulutSolutions/geomap/raw/main/docs/geomap.mp4) · [Build and install](#build) · [First start](#first-start)

All 15 views are free. You can use every feature without an account, license key or launcher. **Fresh imagery needs Wi-Fi.** The firmware connects to the public GeoMap service by default. See [service configuration](SERVICE.md) to use a different source.

## What you can do

- Choose Earth, regional weather, infrared, wind or solar views. Switch views in **Settings → Satellite → Choose satellite** and drag vertically on the map to zoom.
- Play 10–25 frames at three speeds and refresh the selected view every 10, 20 or 30 minutes.
- Adjust theme, custom hue, brightness, night dimming, date, clock format, battery visibility and automatic overlay hiding.
- Read service alerts, track read status and jump to related views when an alert offers a link.
- Rotate the display, save up to five wireless networks and let the radio sleep between downloads.

## Build

Use the Waveshare 480 × 480 CO5300 board with 16 MiB flash and 8 MiB PSRAM. No microSD card is needed for the normal SPK flow. Install PlatformIO Core, open this directory and run the following commands.

```sh
pio test -e native
pio run -e geomap
```

The standalone partition table starts the application at 0x10000 with a 4 MiB slot. It differs from a managed installation. **Do not install as an update to a managed device.** Back up the entire target and use a dedicated test board for a full standalone installation. The build command does not flash a device.

### Install on a dedicated board

Use a blank board with the hardware above. Connect it with a USB data cable and identify its serial port with `pio device list`. The upload writes the bootloader, partition table and application. Disconnect other boards first. Replace `PORT` with the port you identified.

```sh
pio run -e geomap -t upload --upload-port PORT
```

The firmware was tested on a Waveshare ESP32-S3-Touch-AMOLED-2.16. An automated run loaded all 15 views, checked 25 frames per package and returned to the first Earth view. The test board used an existing Wi-Fi profile and partition layout. A fresh installation uses the setup steps below.

## First start

1. Scan the Wi-Fi QR on the display or join the temporary GeoMap network using the password shown. A phone may ask to stay connected without internet.
2. Open [the local setup page](http://192.168.4.1/) on that network. Enter your 2.4 GHz network name and password. The local page uses HTTP over the temporary password-protected access point. It expires after ten minutes.
3. Leave the satellite service field blank to use the included public feed. A manually entered HTTPS origin overrides it. Save and restart. The device automatically requests the catalog and presents a choice of views.
4. Use **Settings → Wi-Fi → Wi-Fi setup** to add, replace or forget a network or change the satellite service. The settings page restarts the display in setup mode. Holding BOOT for five seconds opens the system menu. Factory reset clears local settings, saved networks, alert history and the GeoMap cache. An installation preset and microSD contents remain.

If the clock is unset, the device needs a network that permits time synchronization before it can verify the service certificate. A failed download provides a retry action. An empty device needs an initial successful download before it can play a sequence.

## Service and privacy

The service provides the catalog, time zone, regional alerts and precomputed SPK1 packages. The client accepts an HTTPS origin without credentials, port, path or query. Its certificate must chain to a trusted root in `src/cloudflare_tls.h`. See [Service configuration](SERVICE.md).

Network credentials are stored in the device's local preferences. They never form part of a satellite request. No persistent device identifier, hardware address, license record or crash report is sent to the imagery service. Like any network service, it can observe the connecting IP address, request timing and selected views. The service uses IP-based geography to tailor time zone and alerts. The gateway derives a short-lived daily network key to throttle excess requests. No raw addresses are written to application logs by the gateway. Cloudflare still processes network metadata. The board also uses public time servers. Preferences are not encrypted by this project. Treat flash backups and service presets as private.

## Imagery and licensing

**For information only.** Images and alerts can be delayed or unavailable. Do not rely on GeoMap for weather forecasts, emergency warnings or safety decisions. Use official local services for those purposes.

Open **Settings → About** for the default imagery credits. See [third-party notices](THIRD_PARTY_NOTICES.md) for the satellite products shown in the demo, their sources and the software licenses.

The [MIT License](LICENSE) covers GeoMap’s original application code. Third-party code, fonts, icons, satellite imagery and alert data retain their own terms. No endorsement by NOAA or its partners is implied.
