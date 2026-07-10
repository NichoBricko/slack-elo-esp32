# 🏓 Ping Pong Elo — a Slack bot on an ESP32

A tiny WiFi microcontroller that keeps [Elo](https://en.wikipedia.org/wiki/Elo_rating_system)
ratings for office ping pong. Log matches from Slack; the ESP32 does the math,
posts the rankings, and remembers everything across power cycles.

| Command | What it does |
|---|---|
| `/score @you 3 @opponent 2` | Records a series: the numbers are **sets won** by each player. Every set counts as one rated game (3–2 = five games). |
| `/undo` | Reverses the most recent `/score`. |
| `/scoreboard` | Posts the current rankings. |
| `/register @alice @bob` | Adds players. (Also happens automatically the first time someone appears in a `/score`.) |
| `/register` | Lists who's currently tracked. |

Ratings use standard Elo over the series: `E = 1 / (1 + 10^((opp − you)/400))`
is the expected score per set, and a series of n sets updates
`new = old + K·(setsWon − n·E)`. Beating a stronger opponent earns more. Like
chess (FIDE), **K decays**: a provisional player moves at K=40 until they've
played 30 sets, then stabilises at K=20 — newcomers find their level quickly,
veterans' ratings stay steady. One consequence worth knowing: a favourite who
wins a series *narrower* than their rating predicts (say 3–2 over a much
weaker player) can still lose a few points — that's real Elo, not a bug.

---

## How a microcontroller can be a Slack bot

Normally a Slack bot needs a public web server for Slack to call. This one
doesn't, thanks to **Socket Mode**: the ESP32 makes a single **outbound** TLS
WebSocket connection *to* Slack. That means:

- **No public URL, no port forwarding, no firewall changes** — it works from
  any WiFi with normal internet access, including behind a router at the office.
- Slash commands arrive over that socket as JSON messages; the ESP32 replies
  *inside the acknowledgement* of each message, so it never opens a second
  connection. That keeps it to one TLS session and comfortably within the
  chip's memory.

Player ratings are stored as a JSON file (`/elo.json`) on the ESP32's built-in
flash via **LittleFS**, so a reboot or power loss never loses the scoreboard.

---

## What you need

**Hardware**
- Any **ESP32** dev board with WiFi (classic ESP32, ESP32-S2/S3/C3 all work).
- A USB cable and a WiFi network with internet access.

**Software (all free)**
- **Arduino IDE** (2.x) — https://www.arduino.cc/en/software
- The **ESP32 board package** (installed in Step 2 below).
- Two libraries (installed in Step 2): **ArduinoJson** (v7+) and **WebSockets**
  (the *arduinoWebSockets* library by Markus Sattler / Links2004).

---

## Step 1 — Create the Slack app (≈3 min, in a browser)

The ESP32 talks to Slack through a Slack "app." You create it once.

1. Go to **https://api.slack.com/apps** → **Create New App** → **From a manifest**.
2. Choose your workspace. When asked for the manifest, switch to the **YAML**
   tab and paste this:

   ```yaml
   display_information:
     name: Ping Pong Elo
     description: Elo ratings for office ping pong matches
   features:
     bot_user:
       display_name: pingpong-elo
       always_online: true
     slash_commands:
       - command: /score
         description: Record a ping pong series (sets won per player)
         usage_hint: "@you 3 @opponent 2"
         should_escape: true
       - command: /undo
         description: Undo the most recent recorded match
         should_escape: false
       - command: /scoreboard
         description: Show the current Elo rankings
         should_escape: false
       - command: /register
         description: Register players, or list who's tracked
         usage_hint: "@alice @bob"
         should_escape: true
   oauth_config:
     scopes:
       bot:
         - commands
   settings:
     socket_mode_enabled: true
     org_deploy_enabled: false
     token_rotation_enabled: false
   ```

   This defines the four slash commands and turns on Socket Mode. The
   `should_escape: true` on `/score` and `/register` is what makes Slack send
   the player IDs to the ESP32 (as `<@U123|name>`).

3. Click **Create**.
4. **Basic Information → App-Level Tokens → Generate Token and Scopes.** Give it
   any name, add the **`connections:write`** scope, generate, and **copy the
   token** — it starts with **`xapp-`**. This is the *only* token the ESP32
   needs.
5. **Install App → Install to Workspace → Allow.** This activates the slash
   commands in your workspace.

That's it on the Slack side. (The bot replies through the command itself, so no
other tokens or permissions are required.)

---

## Step 2 — Install the Arduino toolchain

In the **Arduino IDE**:

1. **File → Preferences → Additional boards manager URLs**, add:
   ```
   https://espressif.github.io/arduino-esp32/package_esp32_index.json
   ```
2. **Tools → Board → Boards Manager**, search **esp32**, install
   *"esp32 by Espressif Systems."*
3. **Sketch → Include Library → Manage Libraries**, install both:
   - **ArduinoJson** (by Benoit Blanchon) — make sure it's **v7 or newer**.
   - **WebSockets** (by Markus Sattler) — the *arduinoWebSockets* library.

> This project is verified to build against **ESP32 core 3.3.10**,
> **ArduinoJson 7.4.3**, and **WebSockets 2.7.2**.

---

## Step 3 — Add your WiFi and token

In the `PingPongElo` folder, copy the example config and fill it in:

```
cp config.h.example config.h
```

Edit `config.h`:

```c
#define WIFI_SSID       "your-wifi-name"
#define WIFI_PASS       "your-wifi-password"
#define SLACK_APP_TOKEN "xapp-…"      // the token from Step 1
```

`config.h` holds your secrets and is intentionally kept out of version control.

---

## Step 4 — Flash it

1. Open **`PingPongElo/PingPongElo.ino`** in the Arduino IDE. It automatically
   loads `elo.h`, `store.h`, and `config.h` from the same folder.
2. **Tools menu:**
   - **Board:** your ESP32 model (e.g. *"ESP32 Dev Module"*).
   - **Port:** the USB port your board is on.
   - **Partition Scheme:** choose one that **includes a filesystem**, e.g.
     *"Default 4MB with spiffs"*. This reserves the flash area where LittleFS
     stores `elo.json`. (The sketch uses ~90% of the app partition, so avoid
     "Minimal" schemes with a tiny app region.)
3. Click **Upload**.
4. Open **Tools → Serial Monitor** at **115200 baud**. You should see:
   ```
   WiFi OK, IP 192.168.x.x
   WSS connected.
   Slack hello - ready for commands.
   ```
5. In Slack, type **`/scoreboard`** in any channel. The bot responds.

Leave the ESP32 plugged in anywhere with WiFi. It reconnects automatically if
WiFi drops or Slack rotates the connection, and starts on power-up.

---

## Using it

```
/score @me 3 @colleague 2     → records a 5-set series (3 sets to me, 2 to them)
/scoreboard                   → shows the ranked table
/undo                         → reverses the last /score (e.g. a typo)
/register @alice @bob         → pre-adds players
/register                     → lists tracked players
```

Scores are **sets, not points** — enter how many sets each player won, in the
same order as the names (a `2 - 2` split is fine and rates as a draw). Anyone
not yet tracked is added automatically the first time they appear in a
`/score`. The W/L columns on the scoreboard count sets won and lost.

## How the scoreboard survives reboots

Every `/score`, `/undo`, and `/register` immediately writes the full standings
to **`/elo.json`** on the ESP32's flash (via LittleFS). At boot the sketch
mounts the filesystem and reloads that file *before* accepting commands, so:

- **Power loss or reset:** standings come back exactly as they were.
- **Re-uploading the sketch:** keeps `/elo.json`.
- **A full flash erase** (e.g. "Erase All Flash Before Sketch Upload" = enabled,
  or `esptool erase_flash`): wipes it. To back up first, you can temporarily
  print the file to Serial and copy the JSON.

## Tuning

Optional `#define`s you can add to `config.h`:

| Define | Default | Meaning |
|---|---|---|
| `ELO_K_NEW` | `32` | K while a player is provisional — ratings move fast. |
| `ELO_K_ESTABLISHED` | `16` | K once established — ratings stabilise. |
| `ELO_PROVISIONAL_GAMES` | `20` | Sets played before a player counts as established. |
| `ELO_START` | `1000` | Rating each new player begins at. |

## Good to know

- **Player capacity** is `MAX_PLAYERS` (40) in `store.h` — raise it if your
  league is bigger.
- **`/undo` is single-level:** it reverses the most recent match. It restores
  the exact pre-match ratings (no rounding drift), then there's nothing further
  to undo until the next `/score`.
- **Player names** come from the Slack `@handle` in the command.
- **TLS certificate verification is disabled by default** (`setInsecure()` in
  the sketch). That's fine on a trusted office network for a scoreboard bot. To
  harden it, pin Slack's root CA: pass it to `client.setCACert(rootCA)` in
  `slackGetWsUrl()` and supply a CA/fingerprint to `webSocket.beginSSL(...)` per
  the arduinoWebSockets documentation.

## Files

| File | Purpose |
|---|---|
| `PingPongElo/PingPongElo.ino` | WiFi, Socket Mode connection, command handlers |
| `PingPongElo/elo.h` | The Elo rating math |
| `PingPongElo/store.h` | LittleFS + ArduinoJson persistence (`/elo.json`) |
| `PingPongElo/config.h.example` | Copy to `config.h` and fill in your WiFi + token |

## Troubleshooting

- **Commands do nothing:** open the Serial Monitor. No `WSS connected.`? Check
  WiFi credentials and that the board has internet. No `Slack hello`? Re-check
  the `xapp-…` token and that the app was installed to your workspace (Step 1.5).
- **`connections.open HTTP 401`/`invalid_auth` in Serial:** the `SLACK_APP_TOKEN`
  is wrong — it must be the `xapp-…` app-level token with `connections:write`.
- **Board won't hold data / mount fails:** pick a Partition Scheme that includes
  a filesystem (Step 4).
