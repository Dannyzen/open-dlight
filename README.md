# open-dlight

**`open-dlight` is a free, open-source firmware upgrade and companion app suite for the Google dLight desk lamp.** Out of the box, Google's stock lamp only gives you basic power, brightness, and warmth controls. Installing the `open-dlight` firmware onto your lamp—a two-minute, screwdriver-free upgrade—turns it into a fast, private, cloud-free smart light with features the stock lamp cannot do on its own.

**Once upgraded, your lamp actively helps you through your workday without needing a USB cable or a cloud account.** You get a clean phone and desktop web remote right on your home Wi-Fi (with optional remote access from anywhere over Tailscale), gentle visual 5-minute heads-up pulses before calendar meetings start, automatic "Sit-to-Wake" sunrise lighting when you arrive at your desk with your phone, ambient breathing and candlelight scenes, and direct integration with AI assistants like Claude, Gemini, Antigravity, and Cursor—including physical "Tap-to-Approve" gestures right on the lamp's touch bar. It even keeps working with your existing Google Home app and Nest speakers.

**Best of all, upgrading is completely reversible and safe.** Your lamp has two separate firmware slots built in: Google's original factory software stays untouched in Slot 1, while `open-dlight` installs alongside it in Slot 2. If an update ever fails to finish—or if you ever want the original factory behavior back—a built-in safety timer or a 3-second press of the pinhole button on the back of the lamp switches you right back to Google's original software.

---

## 1. What This Project Is

`open-dlight` is **custom software you install onto your Google dLight**, paired with an optional command-line tool and AI assistant connector. Flashing `open-dlight` unlocks:

- **Built-in Web Remote:** Control power, warmth, brightness, and lighting scenes from any phone or computer browser on your Wi-Fi—no app store download or login required.
- **5-Minute Meeting Warnings:** Connects to your calendar link and gives a calm three-breath light cue 5 minutes before a meeting starts so you never miss a call.
- **Automatic "Sit-to-Wake" Presence:** Gently fades on like a sunrise when your phone comes near your desk, and turns itself off after you leave.
- **AI Assistant & "Tap-to-Approve" Control:** Lets your AI coding or desktop assistant signal when work is done, or pulse warm amber until you tap the lamp to approve an action or swipe down to decline.
- **Ambient Scenes:** Smooth, flicker-free Sunrise, Warm Breathe, Candle Ember, and Cool Chime effects that run directly on the lamp.
- **Google Home Compatibility:** Continues working on your local Wi-Fi with Google Home and Nest voice commands.

*(Note: Before you flash the firmware, the companion CLI can still adjust basic power, brightness, and warmth while plugged in over USB-C—but all wireless, web remote, scene, presence, and AI features require installing the `open-dlight` firmware below.)*

---

## 2. How to Install, Roll Back, and Why You Cannot Brick Your Lamp

### Why You Cannot Brick the Lamp

1. **Google's factory software is never erased.** The lamp stores two independent copies of firmware. `open-dlight` only writes to the second slot and refuses to overwrite Google's factory slot by default.
2. **Automatic 60-second recovery.** The first time a newly installed version starts up, it runs a 60-second safety timer. If the new software does not confirm that it booted cleanly, the lamp automatically restarts into Google's factory software.
3. **Physical 3-second pinhole reset.** At any time, holding the recessed pinhole button on the back of the lamp base for 3 seconds with a paperclip immediately switches the lamp back to Google's original firmware.

> **Important Cable Rule:** Never plug in the round power cord and a computer USB-C cable at the same time. Unplug the power cord from the lamp before connecting USB-C to your computer for setup. When setup is done, unplug USB-C and plug the power cord back in.

### Install `open-dlight` (About 2 Minutes, No Screwdriver Needed)

1. Download **`open_dlight_ged7.bin`** from the [latest GitHub Release](https://github.com/Dannyzen/open-dlight/releases), clone this repository, and set up the helper tool (requires Python 3.11+ and [`uv`](https://docs.astral.sh/uv/)):
   ```sh
   cd py
   uv sync --frozen
   ```
   *(On Windows, run `uv sync --frozen --extra usb` for USB setup.)*

2. **Unplug the lamp's power cord**, plug the lamp into your computer with a **USB-C cable**, and connect the lamp to your 2.4 GHz Wi-Fi network (note the lamp IP address printed at the end):
   ```sh
   uv run open-dlight wifi-provision --ssid "YourWiFiName"
   uv run open-dlight reboot --wait-ip 12
   ```

3. Install `open-dlight` into the lamp's second firmware slot (replace `<your-computer-ip>` with your computer's local Wi-Fi IP address):
   ```sh
   uv run open-dlight usb-ota \
     --firmware /path/to/open_dlight_ged7.bin \
     --advertise-host <your-computer-ip> \
     --i-accept-ota-risk
   ```

4. Save a personal backup copy of your lamp's software and confirm the upgrade (replace `<lamp-ip>` with the lamp IP from Step 2):
   ```sh
   uv run open-dlight wifi-backup --host <lamp-ip> --output my-dlight-backup.tar.gz
   ```

5. **Unplug the USB-C cable** from the lamp and plug its **power cord** back in.

### How to Roll Back to Factory Software

- **On the lamp:** Press and hold the recessed pinhole button on the back of the base with a paperclip for **3 seconds**. The lamp will restart straight into Google's original factory software.
- **From a browser or terminal:** Run `curl -X POST http://<lamp-ip>:3380/api/rollback`.

---

## 3. Once Installed, You're Good to Go!

With the power cord plugged back in, your lamp is live on your Wi-Fi and ready to use:

### Open Your Web Remote
Visit **`http://<lamp-ip>:3380/`** from any phone, tablet, or computer on your Wi-Fi to turn the lamp on or off, adjust warmth and brightness, launch scenes, or toggle Sit-to-Wake.

Want a private `https://` link you can open from anywhere on your own Tailscale network? Run:
```sh
cd py
uv run open-dlight web-proxy --listen-port 13380 --target-host <lamp-ip> &
tailscale serve --bg 13380
```

### Turn On 5-Minute Calendar Meeting Warnings
Point the watcher at your calendar `.ics` link (from Google Calendar, Outlook, or Apple Calendar):
```sh
cd py
uv run open-dlight calendar-watch --host <lamp-ip> --ics-url "https://example.com/your-calendar.ics"
```

### Turn On Automatic "Sit-to-Wake"
Wake your desk with a gentle sunrise when your phone connects nearby, and turn off automatically after 15 minutes away:
```sh
cd py
uv run open-dlight presence --host <lamp-ip> --enable --phone-ip <your-phone-ip> --auto-off-s 900
```

### Trigger Scenes & Physical "Tap-to-Approve" from the Command Line
```sh
cd py
uv run open-dlight fx --host <lamp-ip> thinking_warm_breathe
uv run open-dlight wait-touch --host <lamp-ip>
```

### Connect to Your AI Assistant (Claude, Gemini, Antigravity, Cursor)
Add `open-dlight` as an MCP server so your AI assistant can control the lamp, celebrate completed tasks, and ask for physical tap approval:
```json
{
  "mcpServers": {
    "open-dlight": {
      "command": "uv",
      "args": [
        "--directory",
        "/path/to/open-dlight/py",
        "run",
        "open-dlight",
        "mcp",
        "--host",
        "<lamp-ip>"
      ]
    }
  }
}
```

### Wireless Future Updates
Once `open-dlight` is installed, future updates take about 6 seconds over Wi-Fi—no cables needed:
```sh
cd py
uv run open-dlight wifi-ota --host <lamp-ip> --firmware /path/to/open_dlight_ged7.bin --i-accept-ota-risk
```

---

## Developer Docs & License

Looking for source code details, hardware notes, or ways to contribute? See [`docs/`](docs/), [`CONTRIBUTING.md`](CONTRIBUTING.md), and [`SECURITY.md`](SECURITY.md). Licensed under the [Apache License 2.0](LICENSE).
