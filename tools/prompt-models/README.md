# Interaction prompts

## Review the Xbox and keyboard models

The Xbox face buttons have a round polished shell and beveled A (green), B (red), X (blue), or Y (yellow) inserts. Each fits the corresponding native prompt diameter and pivot. The repeated B uses the deeper body from the repeated Circle prompt. LB/RB and LT/RT follow the native bumper and trigger meshes. LS/RS change the legends on the native click prompts. Stick movement uses the game's own model and has no replacement GLB.

The six white Xbox legends use the game's `GoWIII_en` distance-field atlas and its SMF2 glyph metrics. The exporter reads `R_LANG_EN.WAD` beside `R_UI.WAD` and embeds the rasterized letters in each GLB.

`Keycap.glb` is the single square keyboard model, shaped from the R1 shell. Its default E and the viewer's editable texture use the project's Cinzel Bold. Changing a binding redraws only that texture, preserving case and accents. The standalone HTML embeds the same 12 GLBs as the review directory.

```powershell
$wad = Join-Path $env:GOW3_GAME_DIR 'EXEC/WAD/PS4_LE/R_UI.WAD'
$review = 'tools/local/prompt-models/review'
npm --prefix tools/prompt-models/art install
py tools/prompt-models/art/prepare.py $wad $review
node tools/prompt-models/art/build.mjs $review
```

Open `prompts.html` from the review directory. The viewer uses its own lighting. The game uses its native effects and shaders. The review GLBs are not used in game; `build.py` below makes the in-game meshes.

## In-game prompts

Run from the repository root with Python and Pillow. Set `GOW3_GAME_DIR` to the folder that contains the CUSA01715 game.

```powershell
$wad = Join-Path $env:GOW3_GAME_DIR 'EXEC/WAD/PS4_LE/R_UI.WAD'
py tools/prompt-models/build.py $wad (Join-Path $env:GOW3_GAME_DIR '_rehooked_/textures/R_UI.PROMPTS.WAD')
```

The port loads `R_UI.PROMPTS.WAD` in place of `R_UI.WAD`. The prompts follow the last device used: PlayStation, Xbox or keyboard. Remove the file and restart to restore the original. An existing WAD mod or update takes precedence.

The file is the original WAD with records appended after its last group. `G3_PROMPTS` holds the Xbox textures and the keyboard legend regions. The ` MX_` and ` MK_` meshes are Xbox and keyboard copies of the native prompt meshes. A copy keeps the native groups and parts and replaces some parts' geometry. When the device changes, the port points the native parts at the copy's vertex streams and indices and uploads the textures again. The native HUD keeps its shaders, lights, animation and fire.

- **Xbox:** A/B/X/Y get the round shells with the molded letters. LB/RB and LT/RT get subdivided shells with the `GoWIII_en` legends. LS/RS replace the game's own L3/R3 text.
- **Keyboard:** every button becomes the square key from the R1 shell. The fire rings take the key's shape. The legend is the current binding in Cinzel Bold, drawn again when a binding changes. L3/R3 show the key name in the game's text, shrunk to fit.

R_UI has a fixed 40 MB budget, so the copies are subdivided less than the review models. Adding about 3 MB overflows it.
