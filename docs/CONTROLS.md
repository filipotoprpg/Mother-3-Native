# Controls and the in-game menu bar

The in-game UI is the Dear ImGui menu bar (`gbarecomp/src/runtime/runtime_menu_bar.*`).
The old recomp-ui settings modal is no longer built: it is compiled out in
`runtime.cpp` and only comes back with `-DGBARECOMP_LEGACY_SETTINGS_MODAL=1`.
Every item it offered is now in the bar:

| Old modal item | Where it is in the bar |
|---|---|
| Resume | Jogo > Voltar ao jogo |
| State slot, Save state, Load state | removed in round 45 (see "No save states, rewind or fast-forward") |
| Fullscreen, Window scale, Linear filter | Vídeo |
| View mode (native / 16:9 / adaptive) | Vídeo > Proporção (submenu), Zoom (FOV), Redefinir zoom (the former Widescreen menu; still saved as `[Enhancements]` `aspect` / `zoom`) |
| Audio on/off, Volume | Áudio (Mudo, Volume) |
| Show FPS | Vídeo > Mostrar FPS |
| (new) HD boot screens | Vídeo > Telas de abertura em HD (saved as `[Enhancements]` `hd_boot_screens`, default on; greyed out without images; see `docs/HD_BOOT_SCREENS.md`) |
| Fast-forward, Fast-forward speed, Rewind, Assist Tools switch | removed in round 45 |
| Gyro sensitivity | Melhorias (only if `RunOptions::launcher_expose_gyro`) |
| Game items (`RunOptions::ui_extra_items`) | Melhorias > Opções do jogo (MOTHER 3 contributes none) |

## Opening the bar

The bar is opened and closed by the **Abrir/fechar barra de menu** action: by default
**F10** or **Esc** on the keyboard and **Guide/Home** on a controller. The boot toast
says so from the live bindings ("Pressione F10 ou Esc, ou Home no controle, para
abrir o menu"). The action
opens the bar with focus on "Jogo". If the bar, one of its windows, or a menu opened
with the mouse is open, the action closes all of it. Moving the mouse to the top edge
also shows the bar (mouse-only; the game keeps the keyboard). On a controller, the
D-pad and left stick navigate, A confirms, B goes back one level (submenu, then
window, then the bar itself). Y never activates anything in the bar (the bar owns
ImGui's `GamepadFaceUp` every frame); in the controls window it clears the selected
slot. A pinned bar owns the keyboard and controller, so no menu press reaches the
game.

In a small window (1x) the menus that do not fit beside the window buttons are inside a last one, **Mais**, and long notices
wrap instead of being cut.

## Restarting the game (Jogo > Reiniciar jogo...)

Asks "Reiniciar o jogo? O progresso não salvo será perdido." (Sim/Não; controller B or
the toggle-menu binding cancels). Sim restarts like a power cycle: back through the
BIOS logo and the boot to the title screen. The runner keeps a snapshot of the machine
taken right after bring-up (before any guest instruction);
the request unwinds the guest to the run loop, which flushes the battery save, restores
that snapshot and puts the save chip's live contents back (only its command state
returns to power-on). The `.sav` file is never rewritten by the reset, and the window,
fullscreen mode, aspect/zoom and every setting stay as they are. If the save cannot be
written, the reset is cancelled. The same confirmation is opened by the bindable
**Reiniciar jogo** action (`reset_game`, unbound by default).

## Controls window (Controles > Configurar controles...)

Two tabs, **Teclado** and **Controle** (L/R switch them). Opened from the bar with the
controller, it starts on **Controle**. The name column is titled **Botão**. The first
section, **Botões**, lists the GBA buttons by what they do in MOTHER 3 (the game's
`RunOptions::gba_button_labels`; `keybinds.ini` keys are unchanged):

| Row | GBA button | `keybinds.ini` key |
|---|---|---|
| Confirmar | A | `a` |
| Cancelar/Correr | B | `b` |
| Mapa / Trocar personagem | R | `r` |
| Abrir Menu | Start | `start` |
| Ver vida do grupo | Select | `select` |
| Cima, Baixo, Esquerda, Direita | the directions | `up`, `down`, `left`, `right` |

**L is fixed** and has no row (`RunOptions::fixed_gba_buttons`, MOTHER 3: L). It stays
on its defaults, keyboard **C** and the controller's **L shoulder** (Xbox LB,
PlayStation L1), and still sends GBA L: in the field the game treats it like A
(Confirmar), in the menus it switches to the previous character (R the next one).
Mapping the physical L to GBA A instead would break that menu switch. Fixed buttons
ignore `keybinds.ini`: whatever an older file binds `l`/`l_2` to (keyboard
`[player1]`/`[player1_alt]`, `[controller]`) is replaced by the defaults when the file
is read (`[controls] l is fixed: keybinds.ini binding ignored, default kept` in the
log), and the next save of the file writes the defaults back. The controls window's
footer says where L is ("O botão L é fixo na tecla C." / "... no L."); a slot that
collides with it shows "Também usado em: Confirmar / Trocar personagem (botão L
fixo)". Ajuda > Atalhos e controles lists L with "botão L fixo".

Action names have no parenthesised descriptions: Start is "Abrir Menu",
"Pausar/continuar".

Each action has a *Principal* and an *Alternativa* slot:

- Assign: click, Enter/Space, or controller A on a slot, then press the key/button.
  A keyboard prompt is cancelled by Esc, any controller button, the Cancelar button or
  the 6 s timeout. A controller prompt accepts every controller button (Guide, Y and B
  included), so it is cancelled by Esc, the Cancelar button (mouse) or the timeout.
- Clear: controller Y (by label), Delete/Backspace on the selected slot, or a
  right-click. Backspace/Delete during a prompt also clears.
- Conflicts are drawn in red; the hovered or selected slot's conflict text is shown in
  a tooltip and in the window's status line.
- Key names follow the active keyboard layout for printable keys (ABNT2: the key SDL
  calls `;` shows as `Ç`; the dead keys show as Acento agudo, Trema, Crase, Til,
  Circunflexo); `keybinds.ini` keeps SDL's layout-independent scancode names.
- Controller buttons show their short printed names, without descriptions: Nintendo
  `+`, `-`, `Home`, `L`/`R`, `ZL`/`ZR`, `L3`/`R3`; Xbox `Menu`, `View`, `LB`/`RB`,
  `LT`/`RT`, `LS`/`RS`; PlayStation `X`, `O`, `▢` (U+25A2), `△` (U+25B3), `L1`/`R1`,
  `L2`/`R2`, `L3`/`R3`, `Options`. The UI font (LatoLatin) has no `▢`/`△`: they are
  drawn into the ImGui font atlas as custom glyphs sized from the font's cap height
  (`HostWindow::load_ui_font`), so no system font is needed. The positional top face
  button (Start's default alternative) shows the name of that button on the connected
  pad (Nintendo `X`, Xbox `Y`, PlayStation `△`).
- At small window heights (the default 720x480) the stick panel collapses to one row.

On Windows, the Xbox button can be taken by the Xbox Game Bar. If that happens,
bind another button to the action in Controles > Configurar controles.

## Bindings (`keybinds.ini`, next to the exe)

Every GBA button and host hotkey has 2 keyboard and 2 controller slots. Changes
apply immediately and are saved at once.

| Section | Contents |
|---|---|
| `[player1]` | Keyboard slot 1 of `a b select start right left up down r l` (recomp-ui launcher format: SDL scancode names; other keys preserved) |
| `[player1_alt]` | Keyboard slot 2 of the same buttons |
| `[hotkeys]` | `<action>` / `<action>_2`: `toggle_menu pause fullscreen show_fps reset_game`, values like `Shift+P`, `Alt+Return`, `None` |
| `[controller]` | `<action>` / `<action>_2` for all actions (SDL tokens: `a b x y back guide start leftstick rightstick leftshoulder rightshoulder dpup dpdown dpleft dpright misc1 touchpad`, axes `leftx- leftx+ lefty- lefty+ rightx- rightx+ righty- righty+ lefttrigger righttrigger`), plus `analog_move` and `analog_deadzone` |

When a key is missing, it falls back to the legacy source (`config.ini` `[KeyMap]`
Fullscreen/Pause/DisplayPerf), then to the defaults:

- **Keyboard:** Confirmar (A)=X, Cancelar/Correr (B)=Z, L=C (fixed), Mapa / Trocar personagem (R)=V, Abrir Menu (Start)=Enter, Ver vida do grupo (Select)=Right Shift, arrow keys. F10/Esc = menu, Shift+P = pause (freezes emulation), Alt+Enter/F11 = fullscreen, F = FPS.
- **Controller (by button label, SDL's default):** A=A, B=B, L/R shoulders = L (fixed)/R, + (Start) = Start, − (Back) = Select, D-pad and the left stick (8-way, 25% radial deadzone) = directions, **the TOP face button = Start** (opens MOTHER 3's menu; positional, stored as `facenorth`: Nintendo X, Xbox Y, PlayStation Triangle), the other face buttons unbound, the triggers unbound, Home/Guide = menu bar.

## The debug menu's code

The **Depuração** menu (`src/mother3_debug_menu.cpp`) is hidden at every launch. Entering

> ↑ ↑ ↓ ↓ ← → ← → B A

(GBA buttons, as bound: on the default keyboard the arrows, Z, X) shows it until the game is closed, with the
notice "Menu Depuração liberado". Ajuda > Sobre draws the code, with the names of the connected pad's buttons when
they are not B and A. It works while playing, with the bar open and while paused; not while a key is being chosen in
Configurar controles. The last ten presses must be exactly the code, each within 2 s of the one before; extra presses
before it do not matter. The game still receives the presses made while playing. Nothing is saved: the next launch hides the menu again.

Engine: `RunOptions::button_code` (KEYINPUT bit numbers), `button_code_label`, `on_button_code`;
`HostWindow::set_button_code`; the check is `button_code_step` in `host_window.cpp`.

## No save states, rewind or fast-forward

They were removed from the game in round 45: no menu item, shortcut, setting, command line option or environment
variable brings them back, because the code is not in the executable. Progress is kept by the game's own saves
(`docs/SAVE_SLOTS.md`: 99 slots and the autosave). Lines about them left in an old `config.ini` or `keybinds.ini`
are ignored. Reiniciar jogo stays: it restores a power-on image kept in memory.

A developer's build (`cmake -DGBARECOMP_TEST_TOOLS=ON`) has the test tools: the TCP debug server, `--load-state`,
`--steps` / `--frames` / `--dump-*`, `--no-window`, and the `MOTHER3_DBG*` variables. The option is OFF by default;
never hand out a build made with it.

If a modifier hotkey uses a game button's key (Alt+Enter and Start=Enter), that
game button is held back while the hotkey's modifiers are down.

## Test hook

`GBARECOMP_TEST_VIRTUAL_PAD=nintendo|xbox|ps` attaches an SDL virtual controller
(Switch Pro, Xbox One or DualShock 4 VID:PID) and binds it as the controller.
`GBARECOMP_TEST_VIRTUAL_PAD_CMD=<file>` names a file the runtime polls. Lines
appended to it are executed:

```
down <button> | up <button> | tap <button> [ms] | axis <axis> <value> | stick <x> <y> | release
```

Use `GBARECOMP_INPUT_RECORD=<csv>` to log the KEYINPUT values the game received.
Nothing happens unless these variables are set.
