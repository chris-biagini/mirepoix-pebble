# Mirepoix for Pebble

Your [Mirepoix](https://mirepoix.recipes) grocery list on a Pebble Time 2.

- The list is shown aisle by aisle, with quantities.
- Press **Select** to check an item off or back on.
- Long-press **Select** to refresh.
- The last list is saved on the watch, so it still shows when your phone isn't nearby.

## How it works

- **`src/c/main.c`** runs on the watch. It's written in C because native code with no timers or polling is easiest on the battery.
- **`src/pkjs/index.js`** runs on your phone, inside the Pebble app. It calls the Mirepoix agent API (`groceries.list`, `groceries.check`, `groceries.uncheck`) with your token and sends the list to the watch.
  - A check-off that can't reach the server is saved on the phone and sent later.
  - Network access is limited to `mirepoix.recipes`.

## Build and install

You need [uv](https://docs.astral.sh/uv/) and Python 3.10–3.13.

```sh
uv tool install pebble-tool --python 3.13
pebble sdk install latest
pebble build
pebble install --emulator emery   # try it in the emulator
```

To install it on your watch:

1. In the Pebble app on your phone, turn on **Dev Connection** for the watch.
2. Run `pebble login`, then `pebble install --cloudpebble`.

## Connect it to your kitchen

1. A kitchen owner turns on **Let members connect apps and tools** in Mirepoix's Settings.
2. Under **Settings → Apps and tokens**, create a **Read and change** token.
3. Open this app's settings in the Pebble app and paste the token.

## License

[MIT](LICENSE)
