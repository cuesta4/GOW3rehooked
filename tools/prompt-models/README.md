# RB interaction prompt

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

Open `prompts.html` from the review directory. The viewer uses its own lighting. The game uses its native effects and shaders. The review GLBs are separate from the topology-constrained RB test converter below.

## Native RB test

Run from the repository root with Python and Pillow. Set `GOW3_GAME_DIR` to the folder that contains the CUSA01715 game.

```powershell
$wad = Join-Path $env:GOW3_GAME_DIR 'EXEC/WAD/PS4_LE/R_UI.WAD'
$override = Join-Path $env:GOW3_GAME_DIR '_rehooked_/textures/R_UI.RB.WAD'
py tools/prompt-models/rb.py $wad prototype tools/local/prompt-models/RB.glb
py tools/prompt-models/rb.py $wad convert tools/local/prompt-models/RB.glb $override
```

Start a build of the port with the override in place. Its presence selects the RB prompt for this test on every input device. Remove it from `textures` and restart to restore the original. An existing WAD mod or update takes precedence.

The prototype scales the native 58-vertex bumper and uses a new RB legend. The converter accepts a single indexed GLB mesh with the prototype's vertex and triangle order, applied transforms, and an embedded 256×256 base-color texture. Small changes to position and UVs keep the native skinning, normals, and tangents compatible.

The generated WAD contains a new BC1 texture for the R1 interaction material. The original R1/R2 atlas remains available to other prompts. The native HUD supplies the shader, lights, animation, fire, and Hold text. Generate the WAD from a local dump for each test.
