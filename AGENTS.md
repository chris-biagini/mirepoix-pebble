# Mirepoix for Pebble

A Pebble watchapp that shows a Mirepoix grocery list aisle by aisle and checks items off, plus a plugin that Index can add items through. Three parts:

- `src/c/main.c` runs on the watch: it draws the list, toggles items, and caches the last list.
- `src/pkjs/index.js` runs on the phone inside the Pebble app (PebbleKit JS). It reads the list from the plugin and sends it to the watch.
- `src/plugin/index.js` is the app's [plugin](https://developer.repebble.com/guides/plugins.md), also on the phone. It is the only code that calls the Mirepoix agent API, and the only code that can read the API token (`Pebble.secureStorage`). Its sources and actions are declared under `pebble.plugin` in `package.json`; `src/config.html` is the settings page that talks to it.

The wire contract between the watch and PebbleKit JS (line format, chunking, `Cmd` values) is in the header comment of both files, and the keys are in `messageKeys` in `package.json`. A change to the contract updates all three in the same commit.

## Being a good Pebble citizen

We follow Core Devices' guidance for Pebble apps: the [best practices](https://developer.repebble.com/guides/best-practices.md), [design guidelines](https://developer.repebble.com/guides/design-and-interaction/recommended.md), [communication guides](https://developer.repebble.com/guides/communication/advanced-communication.md), and [program policies](https://developer.repebble.com/legal/program-policies.md). When the code departs from them, fix the code or record the reason next to it. Don't quietly copy an existing departure.

### Docs first

- Index of every page: https://developer.repebble.com/llms.txt. Replace a page's trailing `/` with `.md` to get its Markdown version, and read that before using an API you haven't used in this repo.
- https://developer.repebble.com/api-index.json lists every C and PebbleKit JS symbol, with the platforms it exists on. Check it instead of guessing a signature.
- Much of the older Pebble material on the web predates the Core Devices SDK (4.x, `pebble` tool 5.x). Where they disagree, developer.repebble.com is right.

### Battery

- Nothing runs while the user isn't using the app: no timers, no polling, no `tick_timer_service` or sensor subscriptions, and no repeating animations. Redraw only after a button press or an incoming message.
- Talk to the phone only when the app opens, when the user acts, or when they ask for a refresh. Leave the sniff interval at `SNIFF_INTERVAL_NORMAL`. If a bulk transfer ever needs `SNIFF_INTERVAL_REDUCED`, set it back as soon as the transfer ends.
- Don't drive the backlight (`light_enable`). Keep vibrations short and rare. Core Devices advises no haptics for an action the user is watching on screen; use a short pulse for something that finishes while they aren't looking, and a long pulse for an error that needs them.
- Cache what the watch shows in persistent storage, so launching the app doesn't require a round trip.

### Communication

- The watch sends to the phone only after PebbleKit JS has said it is ready (the `Ready` key).
- Every failed or timed-out message is retried with a growing delay. Stop retrying while the phone is disconnected, and send again when `connection_service` reports it back.
- Send multi-message payloads one at a time: send the next message from the previous one's ack callback (`Pebble.sendAppMessage` success on the phone, `outbox_sent` on the watch), never on a timer.
- Size `app_message_open` buffers to the largest real message, not the maximum.
- Network traffic must be predictable and user-initiated. The only allowed domains are those in `usesPermissions`. Give each permission entry a `reason` and `required`, as manifest version 2 expects.

### Memory and storage

- Read the memory report `pebble build` prints after any change that adds buffers or data. Destroy everything a window creates in its unload handler.
- One persisted value holds at most `PERSIST_DATA_MAX_LENGTH` (256) bytes, and the total budget differs by platform: call `persist_get_max_size()` instead of assuming one. Read and write at launch, on exit, or while the user is already waiting.
- When the persisted format changes, bump a stored schema version and migrate or discard the old data. An app update keeps the old bytes.

### Layout and platforms

- `targetPlatforms` is `["emery"]` today. Core Devices recommends one app that runs on every Pebble, so write code that could ship to other watches: derive sizes from `layer_get_unobstructed_bounds()`, never from screen constants. Choose colors with `PBL_IF_COLOR_ELSE`, and branch on feature defines (`PBL_COLOR`, `PBL_ROUND`, `PBL_MICROPHONE`) rather than `PBL_PLATFORM_*`.
- Adding a platform is a product decision. Ask first, then screenshot every state on that platform's emulator.
- Respect the user's text size where it matters (`preferred_content_size()`). Keep secondary text at 18 px or larger where it fits.

### UI behavior

- Buttons do what they do everywhere on Pebble: Up and Down move, Select acts, Back leaves. Anything non-standard, such as long-press Select to refresh, must be discoverable on screen.
- Every press gets visible feedback immediately, before the phone answers.
- Show connection problems plainly: phone not connected, no internet, setup not done. When showing cached data, say that it's cached.
- First-run setup happens on the phone, so the watch shows a clear "set up in the Pebble app" screen until it's done.

### Privacy and publishing

- The API token lives only in the plugin's `Pebble.secureStorage`. Never log it, send it to the watch, or include it in screenshots or fixtures.
- Collect nothing beyond what the list needs. Anything user- or device-identifying requires the user's consent first.
- Keep `uuid` the same forever, since it's how the appstore matches releases. Each release gets a new numeric `version` (`major.minor.0`).
- "Pebble" appears only referentially ("Mirepoix for Pebble"), never as part of the app name, and never with Pebble logos.

## Commands

The orb's `.agents/setup` installs the pinned `pebble` tool and SDK. To upgrade, change the two versions at its top. Then read the SDK changelog (https://developer.repebble.com/sdk/changelogs/) and do a full build and emulator pass.

Orbs have no display, so add `--vnc` to every command that touches the emulator.

```sh
pebble build                                        # must finish without new warnings
pebble install --emulator emery --vnc               # starts the emulator and PebbleKit JS
pebble screenshot --no-open --emulator emery --vnc .amp/in/artifacts/list.png
pebble emu-button click down --emulator emery --vnc            # up, down, select, back
pebble emu-button click select --duration 1000 --emulator emery --vnc   # long press
pebble emu-bt-connection --connected no --emulator emery --vnc # phone disconnected
pebble logs --emulator emery --vnc                  # streams until stopped; run in the background
pebble kill                                         # stop the emulator; `pebble wipe` also resets its storage
```

`pebble screenshot` does not create directories. Run `pebble <command> --help` for the rest.

## Verifying a change

1. `pebble build`. Check the warnings and the memory report.
2. Install in the emulator, then screenshot and look at each state the change touches. The usual states are: not set up, the list, an item checked, the phone disconnected, and the empty list.
3. For phone-half changes, watch `pebble logs` while driving the app.
4. Stop log streams and run `pebble kill` when done. On a real watch, an open log connection keeps Bluetooth awake and drains both batteries.

## Shipping

- Install on a real watch with `pebble install --cloudpebble`, or with `--phone <IP>` over LAN. Either way, the Pebble app's Dev Connection must be on.
- Publish with `pebble publish`, which requires `pebble login` (a browser sign-in) by the owner. Never publish, or bump `version` for a release, unless asked.
- In an orb, `.agents/resume` restores the owner's login from the personal secret `PEBBLE_FIREBASE_CREDENTIALS`; check it with `pebble login --status`. If it has lapsed, sign in again: plain `pebble login` hangs in an orb, because the sign-in ends by redirecting the owner's browser to `localhost:60000`, which is their computer, not the orb. Run `pebble login --no-open-browser` in the shared terminal and have the owner open the printed URL. Once they've signed in, run `curl -s http://127.0.0.1:60000/` in the orb to finish it. Then save the new `~/.local/share/pebble-sdk/oauth_firebase/firebase_oauth_storage.json` to the secret with manage_amp's `value_file`, so its contents never enter the thread.
- `--cloudpebble` waits at "Waiting for phone to connect…" until the Pebble app has Dev Connection on and is open. The toggle can turn itself off.
- Store screenshots must be exactly the display size (emery is 200×228) with no watch frame. `pebble screenshot --all-platforms` writes them to `screenshots/`.
