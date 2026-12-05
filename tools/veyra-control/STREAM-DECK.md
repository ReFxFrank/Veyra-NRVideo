# Veyra on a Stream Deck

Each button runs `veyra-ctl.ps1` with one command. The script reads the connection
Veyra writes while local control is on, so a button keeps working when the
credential changes: there is nothing to paste into Stream Deck.

## Once

1. In Veyra: **Settings → Recording & Camera → Allow local tools to control Veyra**.
   To have it on without opening Settings each time, also turn on **Turn on local
   control at startup** (it stays off unless you turn it on; see the security
   notes in `docs/LOCAL_CAPTURE_CONTROL.md`).
2. Copy `veyra-ctl.ps1` to a folder **only your account can write to**, for example
   `%USERPROFILE%\Tools\veyra-control\`. Stream Deck runs it with your rights,
   so anyone who can edit it can run code as you.
3. Test it from a terminal:

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File "$env:USERPROFILE\Tools\veyra-control\veyra-ctl.ps1" state
   ```

   It finds `control.json` in the installed Veyra's data folder by itself. For a
   portable copy, pass `-ControlFile <Veyra folder>\runtime_local\user-data-2.0.0\control.json`
   or set `VEYRA_CONTROL_FILE`.

## A button per command (System → Open)

Drag **System → Open** onto a key and set **App / File** to:

```text
powershell -NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File "C:\Users\<you>\Tools\veyra-control\veyra-ctl.ps1" preset next
```

Change the last words for each key:

| Key | Command |
|---|---|
| Next preset | `preset next` |
| Previous preset | `preset prev` |
| A given preset | `preset "Night gaming"` (as saved or as shown; `preset -Name "1080"` for exactly that name, e.g. one that is only digits) |
| Frame gen on / off | `fg on` / `fg off` |
| Next FG multiplier | `fg cycle` |
| FG 3X | `fg 3` (only multipliers the current backend offers) |
| SR on / off | `sr on` / `sr off` |
| NR on / off | `nr on` / `nr off` (master switch, as the hotkey: `on` brings back the layers that were on) |
| Compare on/off | `compare toggle` |
| Split view | `compare split` (`compare original`, `compare off`) |
| Screenshot | `screenshot` |
| Record | `record start` / `record stop` |
| Save replay | `replay save` |

When a command changes something, Veyra shows the same notice as the hotkey (for
example "Preset: Balanced"). When Veyra refuses it (frame generation off, the
engine rejected the setting), its notice says why. A command that changes nothing
(already so) or asks for something that does not exist (a preset name, a multiplier
the backend does not offer) shows nothing in Veyra: the reason is only in the reply.
`veyra-ctl.ps1 presets` lists the preset names.

A Stream Deck key cannot show the script's exit code. To see why a key did nothing,
run the same command in a terminal:

- 0: done, or already so;
- 1: refused or invalid;
- 2: Veyra not running or local control off;
- 3: usage error.

`-WindowStyle Hidden` still flashes a console briefly on some systems. That is
PowerShell starting, not Veyra.

## Alternative: an HTTP request plugin

Any Stream Deck plugin from the Marketplace that sends an HTTP request with a
custom header and no `Origin` header works. Set it to:

- **Method**: `POST`
- **URL**: `http://127.0.0.1:18765/control/preset/next` (any route from `docs/LOCAL_CAPTURE_CONTROL.md`)
- **Header**: `Authorization: Bearer <token>` (from **Copy connection details**)
- **Body**: `{}` with `Content-Type: application/json`, or the route's parameters, e.g. `{"value":3}` for `/control/fg/multiplier`

Downsides:
- The credential changes every time local control is turned on and every time
  Veyra starts. Each change means pasting a new token into every key.
- The plugin keeps the token in your Stream Deck profile and in profile exports, so
  don't share those.
- Some plugins add an `Origin` header, which Veyra refuses.

The script avoids all of this.
