# SPDX-License-Identifier: GPL-2.0-or-later
param([string]$GameDirectory, [ValidateRange(1, 2)][int]$Level = 1, [switch]$Vulkan, [switch]$VulkanFull, [switch]$GpuAv,
      [int]$DumpStop = -1, [string[]]$Env = @(),
      [ValidateSet('trace', 'debug', 'info', 'warning', 'error', 'critical', 'off')][string]$LogLevel)
$ErrorActionPreference = 'Stop'
if (!$GameDirectory) {
    # Deployed in <game>\_rehooked_\tools.
    $scriptGame = if ((Split-Path -Leaf (Split-Path -Parent $PSScriptRoot)) -eq '_rehooked_') { Split-Path -Parent (Split-Path -Parent $PSScriptRoot) } else { $PSScriptRoot }
    $GameDirectory = if (Test-Path -LiteralPath (Join-Path $scriptGame 'gow3.exe')) { $scriptGame } else { $env:GOW3_GAME_DIR }
    if (!$GameDirectory) { throw 'Pass -GameDirectory or set GOW3_GAME_DIR to the game folder' }
}
$GameDirectory = (Resolve-Path -LiteralPath $GameDirectory).Path
$executable = Join-Path $GameDirectory 'gow3.exe'
if (!(Test-Path -LiteralPath $executable -PathType Leaf)) { throw "gow3.exe not found: $executable" }
$start = [System.Diagnostics.ProcessStartInfo]::new()
$start.FileName = (Resolve-Path -LiteralPath $executable).Path
$start.WorkingDirectory = Split-Path -Parent $start.FileName
$start.UseShellExecute = $false
# Change only the child's environment, including inherited fault/dump experiments.
foreach ($name in @($start.EnvironmentVariables.Keys)) { if ($name -like 'GOW3_*') { $start.EnvironmentVariables.Remove($name) } }
# GOW3_DEBUG=1 turns on standard diagnostics; GOW3_DEBUG=2 enables deep diagnostics (textures, Vulkan validation, S4, stats, prof, drawlog...).
$start.EnvironmentVariables['GOW3_DEBUG'] = "$Level"
# F9 frame dump: the dumped frame stops after this draw (its targets show the intermediate state).
if ($DumpStop -ge 0) { $start.EnvironmentVariables['GOW3_DUMP_STOP'] = "$DumpStop" }
# Orbis HLE log level (default info: the per-frame trace and debug lines are dropped before formatting); -LogLevel trace
# brings every call back, and each stub logs every call instead of its first.
if ($LogLevel) { $start.EnvironmentVariables['GOW3_LOG_LEVEL'] = $LogLevel }
# Experiment toggles: -Env NAME=VALUE,NAME=VALUE.
foreach ($v in $Env -split ',') { $name, $value = $v -split '=', 2; $start.EnvironmentVariables[$name] = $value }
# -VulkanFull: -Vulkan plus synchronization validation (across command buffers and queues) and best practices (NVIDIA's too).
# -GpuAv: -Vulkan plus GPU-assisted validation (out-of-bounds and invalid addresses checked inside every shader), with JIT shaders
# and no shader cache, so every shader is made from SPIR-V the layer can instrument; slow, for short reproducible scenes.
# Findings: research/vk-validation.md.
$layer_settings = @{}
if ($VulkanFull) {
    $layer_settings = @{ VALIDATE_SYNC = 'true'; SYNCVAL_SUBMIT_TIME_VALIDATION = 'true'; SYNCVAL_SHADER_ACCESSES_HEURISTIC = 'true'
                         VALIDATE_BEST_PRACTICES = 'true'; VALIDATE_BEST_PRACTICES_NVIDIA = 'true' }
}
if ($GpuAv) {
    $layer_settings['GPUAV_ENABLE'] = 'true'
    $start.EnvironmentVariables['GOW3_JIT_ONCE'] = '1'
    $start.EnvironmentVariables['GOW3_NO_SHADER_CACHE'] = '1'
}
foreach ($key in $layer_settings.Keys) { $start.EnvironmentVariables["VK_KHRONOS_VALIDATION_$key"] = $layer_settings[$key] }
$Vulkan = $Vulkan -or $VulkanFull -or $GpuAv
# Khronos validation from the Vulkan SDK, logged to gow3.log (also active in -Level 2 unless GOW3_VK_VALIDATE=0).
if ($Vulkan -or $Level -ge 2) {
    if ($Vulkan) { $start.EnvironmentVariables['GOW3_VK_VALIDATE'] = '1' }
    $start.EnvironmentVariables.Remove('VK_LOADER_LAYERS_DISABLE')
    $layers = Join-Path $(if ($env:VULKAN_SDK) { $env:VULKAN_SDK } else { "$env:GOW3_SDK_DIR\VulkanSDK" }) 'Bin'
    if (Test-Path -LiteralPath (Join-Path $layers 'VkLayer_khronos_validation.json')) { $start.EnvironmentVariables['VK_LAYER_PATH'] = $layers }
}
$process = [System.Diagnostics.Process]::Start($start)
try { $process.WaitForExit(); $code = $process.ExitCode } finally { $process.Dispose() }
exit $code
