[CmdletBinding()]
param(
    [string]$Root = "",
    [string]$GodotBinary = "",
    [string]$OutputRoot = "",
    [ValidateRange(0, 20)]
    [int]$RuntimeLoops = 3,
    [switch]$SkipQA,
    [switch]$SkipPainterly,
    # PR-11b-2: the runtime report that carries the GPU painterly refusal proof (815_ready).
    # Defaults to the report baseline_qa.yml writes for the streaming-gpu-ci profile.
    [string]$PainterlyRefusalReport = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"
# PowerShell 7 can convert native stderr lines into PowerShell errors when
# ErrorActionPreference=Stop. Godot logs many "ERROR:" lines to stderr even on
# successful runs, so keep native stderr as plain output.
if (Get-Variable -Name PSNativeCommandUseErrorActionPreference -ErrorAction SilentlyContinue) {
    $PSNativeCommandUseErrorActionPreference = $false
}

# `windows` on Windows, `x11` elsewhere (the Linux GPU runner renders on the real
# Xorg of the NVIDIA GPU at DISPLAY=:0). PowerShell 5.1 has no $IsWindows, hence
# the explicit platform test.
$GodotDisplayDriver = "x11"
if ([System.Environment]::OSVersion.Platform -eq [System.PlatformID]::Win32NT) {
    $GodotDisplayDriver = "windows"
}

function Resolve-RepoRoot {
    param([string]$ExplicitRoot)

    if (-not [string]::IsNullOrWhiteSpace($ExplicitRoot)) {
        return (Resolve-Path -LiteralPath $ExplicitRoot).Path
    }

    $scriptDir = Split-Path -Parent $PSCommandPath
    return (Resolve-Path -LiteralPath (Join-Path $scriptDir "../..")).Path
}

function Resolve-GodotBinaryPath {
    param(
        [string]$ExplicitBinary,
        [string]$RepoRoot
    )

    if (-not [string]::IsNullOrWhiteSpace($ExplicitBinary)) {
        return (Resolve-Path -LiteralPath $ExplicitBinary).Path
    }

    $candidates = @(
        (Join-Path $RepoRoot "bin/godot.windows.editor.dev.x86_64.console.exe"),
        (Join-Path $RepoRoot "bin/godot.windows.editor.dev.x86_64.exe"),
        (Join-Path $RepoRoot "bin/godot.windows.editor.x86_64.console.exe"),
        (Join-Path $RepoRoot "bin/godot.windows.editor.x86_64.exe"),
        (Join-Path $RepoRoot "bin/godot.linuxbsd.editor.dev.x86_64"),
        (Join-Path $RepoRoot "bin/godot.linuxbsd.editor.x86_64")
    )

    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            return (Resolve-Path -LiteralPath $candidate).Path
        }
    }

    throw "Could not resolve Godot binary. Pass -GodotBinary explicitly."
}

function Resolve-PythonCommand {
    $python = Get-Command python -ErrorAction SilentlyContinue
    if ($python) {
        return @("python")
    }

    $py = Get-Command py -ErrorAction SilentlyContinue
    if ($py) {
        return @("py", "-3")
    }

    throw "Could not find Python launcher (python/py) on PATH."
}

function Get-RelativePath {
    param(
        [string]$BasePath,
        [string]$ChildPath
    )

    try {
        return [System.IO.Path]::GetRelativePath($BasePath, $ChildPath)
    } catch {
        return $ChildPath
    }
}

function Write-MarkdownFile {
    param(
        [string]$Path,
        [string[]]$Lines
    )

    [string]::Join([Environment]::NewLine, $Lines) | Set-Content -LiteralPath $Path -Encoding UTF8
}

function Invoke-LoggedCommand {
    param(
        [string]$Name,
        [string[]]$Command,
        [string]$WorkingDirectory,
        [string]$LogPath,
        [switch]$RequireNativeExit
    )

    if ($Command.Count -lt 1) {
        throw "Command for '$Name' is empty."
    }

    $exe = $Command[0]
    $commandArgs = @()
    if ($Command.Count -gt 1) {
        $commandArgs = $Command[1..($Command.Count - 1)]
    }

    Write-Host ""
    Write-Host "=== $Name ==="
    Write-Host "$exe $($commandArgs -join ' ')"

    $start = Get-Date
    $exitCode = 1
    $errorText = $null
    $previousErrorActionPreference = $ErrorActionPreference
    $hadNativePreference = $false
    $previousNativePreference = $null

    # QA prerequisites must not inherit a previous command's native exit.
    # A launch error can otherwise leave LASTEXITCODE null or unchanged even
    # though no native child ran. Reset before invocation preparation too.
    if ($RequireNativeExit) { $global:LASTEXITCODE = $null }

    try {
        Push-Location $WorkingDirectory

        # Native tools (Godot) emit "ERROR:" lines on stderr for recoverable runtime
        # conditions. In strict PowerShell modes this can be promoted into terminating
        # errors, so run the native invocation with local relaxed preferences only.
        if (Get-Variable -Name PSNativeCommandUseErrorActionPreference -ErrorAction SilentlyContinue) {
            $hadNativePreference = $true
            $previousNativePreference = $PSNativeCommandUseErrorActionPreference
            $PSNativeCommandUseErrorActionPreference = $false
        }
        $ErrorActionPreference = "SilentlyContinue"

        & $exe @commandArgs 2>&1 | Tee-Object -FilePath $LogPath | Out-Host
        if ($null -eq $LASTEXITCODE) {
            if ($RequireNativeExit) {
                $exitCode = $null
                $errorText = "Native invocation did not produce a fresh exit code."
                $errorText | Tee-Object -FilePath $LogPath -Append | Out-Null
            } else {
                $exitCode = 0
            }
        } else {
            $exitCode = [int]$LASTEXITCODE
        }
    } catch {
        $errorText = $_.Exception.Message
        ($_ | Out-String) | Tee-Object -FilePath $LogPath -Append | Out-Null
        if ($RequireNativeExit) {
            $exitCode = $global:LASTEXITCODE
        } else {
            $exitCode = 1
        }
    } finally {
        if ($hadNativePreference) {
            $PSNativeCommandUseErrorActionPreference = $previousNativePreference
        }
        $ErrorActionPreference = $previousErrorActionPreference
        Pop-Location
    }

    $duration = [Math]::Round(((Get-Date) - $start).TotalSeconds, 2)

    $record = [pscustomobject]@{
        name = $Name
        executable = $exe
        arguments = ($commandArgs -join " ")
        working_directory = $WorkingDirectory
        log_path = $LogPath
        exit_code = $exitCode
        # `passed` is the verdict every readiness boolean reads. For a plain
        # command it is the exit code; Set-RuntimeMarkerVerdict tightens it for
        # runtime scenarios, whose exit code alone cannot tell a skip from a pass.
        passed = ($exitCode -eq 0)
        duration_seconds = $duration
        error = $errorText
    }
    if ($RequireNativeExit) {
        # Preserve this target's existing verdict; native completion can only
        # tighten it, and must not Add-Member over its existing passed property.
        $record.passed = [bool]$record.passed -and (
            $null -ne $exitCode -and $exitCode -eq 0 -and $null -eq $errorText
        )
    }
    return $record
}

# The runtime scenarios print `[RUNTIME_SKIP] <reason>` and then quit(0) when no
# local RenderingDevice is available, so exit code 0 is shared by "ran and
# passed" and "did not run" (#1164 / N-27). Classify like
# tests/runtime/run_runtime_validation.py: a skip or fail marker anywhere in the
# log makes the run not-passed (over-matching only makes this stricter), and a
# pass requires exactly one positive `[RUNTIME_PASS]` completion marker at the
# start of a line (gs_runtime_report.gd emit_pass()).
$RuntimeSkipMarkerPattern = '\[RUNTIME_SKIP\]'
$RuntimeFailMarkerPattern = '\[RUNTIME_FAIL\]'
$RuntimePassMarkerPattern = '^\s*\[RUNTIME_PASS\]'

function Set-RuntimeMarkerVerdict {
    param([object]$Record)

    $passCount = 0
    $skipCount = 0
    $failCount = 0
    if (Test-Path -LiteralPath $Record.log_path) {
        $passCount = @(Select-String -LiteralPath $Record.log_path -Pattern $RuntimePassMarkerPattern -CaseSensitive -ErrorAction SilentlyContinue).Count
        $skipCount = @(Select-String -LiteralPath $Record.log_path -Pattern $RuntimeSkipMarkerPattern -ErrorAction SilentlyContinue).Count
        $failCount = @(Select-String -LiteralPath $Record.log_path -Pattern $RuntimeFailMarkerPattern -ErrorAction SilentlyContinue).Count
    }

    $Record | Add-Member -NotePropertyName runtime_pass_markers -NotePropertyValue $passCount -Force
    $Record | Add-Member -NotePropertyName runtime_skip_markers -NotePropertyValue $skipCount -Force
    $Record | Add-Member -NotePropertyName runtime_fail_markers -NotePropertyValue $failCount -Force
    $Record.passed = (
        ([int]$Record.exit_code -eq 0) -and
        ($passCount -eq 1) -and
        ($skipCount -eq 0) -and
        ($failCount -eq 0)
    )
    return $Record
}

function Get-ResultByName {
    param(
        [System.Collections.IEnumerable]$Results,
        [string]$Name
    )

    return $Results | Where-Object { $_.name -eq $Name } | Select-Object -First 1
}

function Test-ResultPassed {
    param(
        [System.Collections.IEnumerable]$Results,
        [string]$Name
    )

    $result = Get-ResultByName -Results $Results -Name $Name
    return ($null -ne $result -and [bool]$result.passed)
}

function Get-RuntimeMetricsFromLog {
    param([string]$LogPath)

    if (-not (Test-Path -LiteralPath $LogPath)) {
        return $null
    }

    $markerMatches = @(Select-String -Path $LogPath -Pattern '^\[RUNTIME_METRICS\]\s*(\{.*\})\s*$' -ErrorAction SilentlyContinue)
    if ($markerMatches.Count -eq 0) {
        return $null
    }

    $lastMatch = $markerMatches[-1]
    $jsonPayload = $lastMatch.Matches[0].Groups[1].Value
    if ([string]::IsNullOrWhiteSpace($jsonPayload)) {
        return $null
    }

    try {
        return $jsonPayload | ConvertFrom-Json
    } catch {
        return $null
    }
}

function Mark-Check {
    param([bool]$Value)

    if ($Value) {
        return "[x]"
    }

    return "[ ]"
}

function Test-ObjectHasProperty {
    param(
        [object]$Object,
        [string]$Name
    )

    if ($null -eq $Object) {
        return $false
    }

    if ($Object -is [System.Collections.IDictionary]) {
        return $Object.Contains($Name)
    }

    return $null -ne $Object.PSObject.Properties[$Name]
}

function Get-ObjectPropertyValue {
    param(
        [object]$Object,
        [string]$Name,
        [object]$Default = $null
    )

    if ($null -eq $Object) {
        return $Default
    }

    if ($Object -is [System.Collections.IDictionary]) {
        if ($Object.Contains($Name)) {
            return $Object[$Name]
        }
        return $Default
    }

    $property = $Object.PSObject.Properties[$Name]
    if ($null -ne $property) {
        return $property.Value
    }

    return $Default
}

$Root = Resolve-RepoRoot -ExplicitRoot $Root
$GodotBinary = Resolve-GodotBinaryPath -ExplicitBinary $GodotBinary -RepoRoot $Root
$PythonCommand = @(Resolve-PythonCommand)
if ([string]::IsNullOrWhiteSpace($PainterlyRefusalReport)) {
    $PainterlyRefusalReport = Join-Path $Root "tests/runtime/runtime_validation_report_streaming_gpu_ci.json"
}

if ([string]::IsNullOrWhiteSpace($OutputRoot)) {
    $OutputRoot = Join-Path $Root "artifacts/evidence"
}

$timestamp = Get-Date -Format "yyyyMMdd_HHmmss"
$runDir = Join-Path $OutputRoot $timestamp
$loopDir = Join-Path $runDir "runtime_loops"

New-Item -ItemType Directory -Force -Path $runDir | Out-Null
New-Item -ItemType Directory -Force -Path $loopDir | Out-Null

$results = @()

Write-Host "Repository root: $Root"
Write-Host "Godot binary:    $GodotBinary"
Write-Host "Output folder:   $runDir"

$commit = (& git -C $Root rev-parse HEAD 2>$null).Trim()
if ([string]::IsNullOrWhiteSpace($commit)) {
    $commit = "UNKNOWN"
}
$commit | Set-Content -LiteralPath (Join-Path $runDir "commit.txt") -Encoding ASCII

$versionLog = Join-Path $runDir "godot_version.log"
$previousErrorActionPreference = $ErrorActionPreference
$ErrorActionPreference = "SilentlyContinue"
# The release candidate gate compares the build suffix with $commit (#1863). Null when nothing was printed.
$godotVersion = $null
& $GodotBinary --version 2>&1 | Tee-Object -FilePath $versionLog | ForEach-Object {
    if ($_ -is [string] -and $_.Trim()) { $godotVersion = $_.Trim() }
}
$ErrorActionPreference = $previousErrorActionPreference

# The module doctest lanes are NOT run here. They need no GPU, and the hosted jobs of
# the same workflow (baseline_qa.yml `cpu-tests`, matrix `lane_set`) run all of them on
# the same commit; the second run here held the GPU runner for 31 of 68 minutes
# (measured 2026-12-22). summary.json therefore carries a status, never a verdict.
$moduleTestsStatus = "NOT_RUN_HERE"
$moduleTestsCoveredBy = "baseline_qa.yml cpu-tests, all lane sets (GitHub-hosted, same commit)"

$runtimeScripts = @(
    @{ name = "runtime_interactive_state"; script = "tests/runtime/test_interactive_state.gd" },
    @{ name = "runtime_engine_capabilities"; script = "tests/runtime/test_engine_capabilities.gd" },
    @{ name = "runtime_hlod_streaming_stress"; script = "tests/runtime/test_hlod_streaming_stress.gd" },
    @{ name = "runtime_world_streaming_gate"; script = "tests/runtime/test_world_streaming_gate.gd" }
)

# The repository root has no project.godot, and an editor binary then opens the project manager over the picture. A script that
# reads the window or times its frames runs in the project that run_runtime_validation.py uses for it.
$hlodProject = "tests/runtime/hlod_main_view_project"
$hlodProjectScripts = @("runtime_hlod_streaming_stress", "runtime_world_streaming_gate")

function Get-RuntimeCommand {
    param([hashtable]$RuntimeScript)

    $projectPath = $Root
    $scriptPath = $RuntimeScript.script
    if ($hlodProjectScripts -contains $RuntimeScript.name) {
        $projectPath = Join-Path $Root $hlodProject
        $scriptPath = Join-Path $Root $RuntimeScript.script
    }
    return @(
        $GodotBinary,
        "--path", $projectPath,
        "--display-driver", $GodotDisplayDriver,
        "--rendering-driver", "vulkan",
        "--rendering-method", "forward_plus",
        "--render-thread", "safe",
        "--script", $scriptPath
    )
}

foreach ($runtimeScript in $runtimeScripts) {
    $cmd = Get-RuntimeCommand -RuntimeScript $runtimeScript
    $result = Invoke-LoggedCommand -Name $runtimeScript.name -Command $cmd -WorkingDirectory $Root -LogPath (Join-Path $runDir ($runtimeScript.name + ".log"))
    $result = Set-RuntimeMarkerVerdict -Record $result
    $results += $result
}

if ($RuntimeLoops -gt 0) {
    for ($i = 1; $i -le $RuntimeLoops; $i++) {
        foreach ($runtimeScript in $runtimeScripts) {
            $loopName = ("loop{0:D2}_{1}" -f $i, $runtimeScript.name)
            $cmd = Get-RuntimeCommand -RuntimeScript $runtimeScript
            $loopResult = Invoke-LoggedCommand -Name $loopName -Command $cmd -WorkingDirectory $Root -LogPath (Join-Path $loopDir ($loopName + ".log"))
            $loopResult = Set-RuntimeMarkerVerdict -Record $loopResult
            $results += $loopResult
        }
    }
}

$qaPreparationFailed = $false
$qaPreparationReason = ""
$qaPreparationStatus = "SKIPPED"
$qaInvocationAttempted = $false
$qaActuallyInvoked = $false
$qaResult = $null
$qaResultsPath = $null
$qaLogPath = $null
if (-not $SkipQA) {
    $qaPreparationStatus = "NOT_RUN_PREPARATION_FAILED"
    $qaProjectPath = Join-Path $Root "tests\examples\godot\test_project"
    $qaAttemptDirectory = Join-Path $runDir ("qa_" + (New-Guid).ToString())
    try {
        # Unlike the overall timestamp directory, QA outputs must be exclusively
        # owned by this attempt. Never reuse or delete an existing candidate.
        New-Item -ItemType Directory -Path $qaAttemptDirectory -ErrorAction Stop | Out-Null
    } catch {
        $qaPreparationFailed = $true
        $qaPreparationReason = "Could not reserve fresh QA output directory: " + $_.Exception.Message
    }
    if (-not $qaPreparationFailed) {
        $qaResultsPath = Join-Path $qaAttemptDirectory "qa_results.json"
        $qaLogPath = Join-Path $qaAttemptDirectory "qa_runner.log"
        $importCommand = @($GodotBinary, "--headless", "--path", $qaProjectPath, "--import")
        $importResult = Invoke-LoggedCommand -Name "qa_import" -Command $importCommand -WorkingDirectory $Root -LogPath (Join-Path $qaAttemptDirectory "qa_import.log") -RequireNativeExit
        $results += $importResult
        if (-not $importResult.passed) {
            $qaPreparationFailed = $true
            $qaPreparationReason = "QA import did not complete successfully."
        } else {
            $verifyLogPath = Join-Path $qaAttemptDirectory "qa_import_verify.log"
            $verifyCommand = @($GodotBinary, "--headless", "--path", $qaProjectPath, "--script", (Join-Path $Root "tests\ci\verify_qa_imports.gd"))
            $verifyResult = Invoke-LoggedCommand -Name "qa_import_verify" -Command $verifyCommand -WorkingDirectory $Root -LogPath $verifyLogPath -RequireNativeExit
            $markerCount = @(Get-Content -LiteralPath $verifyLogPath -ErrorAction SilentlyContinue | Where-Object {
                $_ -cmatch '^QA_IMPORTS_VERIFIED count=[1-9][0-9]* skipped=[0-9]+$'
            }).Count
            $verifyResult.passed = $verifyResult.passed -and ($markerCount -eq 1)
            $verifyResult | Add-Member -NotePropertyName marker_count -NotePropertyValue $markerCount
            $results += $verifyResult
            if (-not $verifyResult.passed) {
                $qaPreparationFailed = $true
                $qaPreparationReason = "QA import verification requires exit zero and exactly one fresh complete marker."
            }
        }
        if (-not $qaPreparationFailed) {
            $qaPreparationStatus = "PREPARED"
            $qaCommand = @(
                $GodotBinary,
                "--path", $qaProjectPath,
                "--script", "res://scripts/qa_test_runner.gd",
                "--qa-output", $qaResultsPath
            )
            $qaInvocationAttempted = $true
            $qaResult = Invoke-LoggedCommand -Name "qa_runner" -Command $qaCommand -WorkingDirectory $Root -LogPath $qaLogPath -RequireNativeExit
            $qaActuallyInvoked = $null -ne $qaResult.exit_code
            $results += $qaResult
        }
    }
}

# PR-11b-2: the painterly regression harness (scripts/tools/run_painterly_regression.gd) was deleted with
# the screen-space painterly pass; the toggle smoke stays.
if (-not $SkipPainterly) {
    $painterlyToggleCommand = @(
        $GodotBinary,
        "--headless",
        "--path", $Root,
        "--script", "tests/examples/godot/test_toggle_painterly.gd"
    )
    $painterlyToggleResult = Invoke-LoggedCommand -Name "painterly_toggle_smoke" -Command $painterlyToggleCommand -WorkingDirectory $Root -LogPath (Join-Path $runDir "painterly_toggle_smoke.log")
    $results += $painterlyToggleResult
}

# Timestamp collisions can leave old parent QA logs or older QA directories.
# Exclude all such QA paths, then enroll only this attempt's actual log records.
$allLogFiles = @(Get-ChildItem -Path $runDir -Recurse -Filter *.log -File | Where-Object {
    $relative = Get-RelativePath -BasePath $runDir -ChildPath $_.FullName
    $_.Name -notlike "qa_*" -and $relative -notmatch '(^|[\\/])qa_[^\\/]+[\\/]'
})
foreach ($record in @($results | Where-Object { $_.name -in @("qa_import", "qa_import_verify", "qa_runner") })) {
    if (Test-Path -LiteralPath $record.log_path) {
        $allLogFiles += Get-Item -LiteralPath $record.log_path
    }
}
$signatureRules = @(
    @{ id = "runtime_skip"; regex = $RuntimeSkipMarkerPattern },
    @{ id = "gpu_sort_fallback"; regex = "Radix sort failed; falling back|GPU sorter never executed" },
    @{ id = "leak"; regex = "\bleak(ed)?\b" },
    @{ id = "invalid_free"; regex = "invalid free|Invalid ID" },
    @{ id = "streaming_invariant"; regex = "\[Streaming\] Invalid chunk state" }
)

$signatureHits = @()
foreach ($rule in $signatureRules) {
    $ruleMatches = @()
    if ($allLogFiles.Count -gt 0) {
        $ruleMatches = @(Select-String -Path $allLogFiles.FullName -Pattern $rule.regex -CaseSensitive:$false -ErrorAction SilentlyContinue)
    }
    foreach ($match in $ruleMatches) {
        $signatureHits += [pscustomobject]@{
            rule = $rule.id
            pattern = $rule.regex
            file = Get-RelativePath -BasePath $runDir -ChildPath $match.Path
            line = $match.LineNumber
            text = $match.Line.Trim()
        }
    }
}

if ($signatureHits.Count -gt 0) {
    ($signatureHits | ForEach-Object {
        "{0} | {1}:{2} | {3}" -f $_.rule, $_.file, $_.line, $_.text
    }) | Set-Content -LiteralPath (Join-Path $runDir "signature_hits.txt") -Encoding UTF8
} else {
    "No signature hits." | Set-Content -LiteralPath (Join-Path $runDir "signature_hits.txt") -Encoding UTF8
}

($signatureHits | ConvertTo-Json -Depth 6) | Set-Content -LiteralPath (Join-Path $runDir "signature_hits.json") -Encoding UTF8

$qaSummary = $null
$qaOutputsCurrent = $qaActuallyInvoked -and $null -ne $qaResult -and $null -eq $qaResult.error -and $null -ne $qaResult.exit_code
if ($qaOutputsCurrent -and (Test-Path -LiteralPath $qaResultsPath)) {
    try {
        $qaSummary = Get-Content -LiteralPath $qaResultsPath -Raw | ConvertFrom-Json
    } catch {
        $qaSummary = $null
    }
}

$qaStreamingVisualScene = "res://scenes/qa/qa_stream_visual_smoke.tscn"
$qaStreamingVisualResult = $null
if ($null -ne $qaSummary -and $null -ne $qaSummary.results) {
    $qaStreamingVisualResult = $qaSummary.results | Where-Object { $_.scene -eq $qaStreamingVisualScene } | Select-Object -First 1
}
$qaStreamingVisualPresent = $null -ne $qaStreamingVisualResult
$qaStreamingVisualPassed = $qaStreamingVisualPresent -and [bool]$qaStreamingVisualResult.passed
$qaStreamingVisualMessage = ""
if ($qaStreamingVisualPresent -and $null -ne $qaStreamingVisualResult.message) {
    $qaStreamingVisualMessage = [string]$qaStreamingVisualResult.message
}
$qaStreamingVisualSkipped = $qaStreamingVisualMessage -match '\[QA_SKIP\]'
$qaStreamingVisualInfraFailurePatterns = @(
    '^Scene not found$',
    '^Failed to load scene$',
    '^Failed to instantiate$',
    '^No GSQATest found$'
)
$qaStreamingVisualInfraFailure = $false
if ($qaStreamingVisualPresent) {
    $qaStreamingVisualInfraFailure = @($qaStreamingVisualInfraFailurePatterns | Where-Object {
        $qaStreamingVisualMessage -match $_
    }).Count -gt 0
}
$qaStreamingVisualGateRequired = $true

$runtimeLogPaths = @()
foreach ($runtimeScript in $runtimeScripts) {
    $runtimeRecord = Get-ResultByName -Results $results -Name $runtimeScript.name
    if ($null -ne $runtimeRecord) {
        $runtimeLogPaths += $runtimeRecord.log_path
    }
}

$runtimeHeadlessHits = @()
if ($runtimeLogPaths.Count -gt 0) {
    $runtimeHeadlessHits = @(Select-String -Path $runtimeLogPaths -Pattern $RuntimeSkipMarkerPattern -CaseSensitive:$false -ErrorAction SilentlyContinue)
}

$runtimeMetrics = [ordered]@{}
foreach ($runtimeScript in $runtimeScripts) {
    $runtimeRecord = Get-ResultByName -Results $results -Name $runtimeScript.name
    if ($null -eq $runtimeRecord) {
        continue
    }
    $runtimeMetricPayload = Get-RuntimeMetricsFromLog -LogPath $runtimeRecord.log_path
    if ($null -ne $runtimeMetricPayload) {
        $runtimeMetrics[$runtimeScript.name] = $runtimeMetricPayload
    }
}

$streamingBudgetMetrics = $null
$streamingBudgetBaselineTier = ""
$streamingBudgetBaselinePassed = $false
$streamingBudgetTiers = @()
if ($runtimeMetrics.Contains("runtime_hlod_streaming_stress")) {
    $streamingBudgetMetrics = $runtimeMetrics["runtime_hlod_streaming_stress"]
}
if ($null -ne $streamingBudgetMetrics) {
    $baselineTier = Get-ObjectPropertyValue -Object $streamingBudgetMetrics -Name "baseline_tier"
    if ($null -ne $baselineTier) {
        $streamingBudgetBaselineTier = [string]$baselineTier
    }
    if (Test-ObjectHasProperty -Object $streamingBudgetMetrics -Name "baseline_passed") {
        $streamingBudgetBaselinePassed = [bool](Get-ObjectPropertyValue -Object $streamingBudgetMetrics -Name "baseline_passed")
    }
    $tiers = Get-ObjectPropertyValue -Object $streamingBudgetMetrics -Name "tiers"
    if ($null -ne $tiers) {
        $streamingBudgetTiers = @($tiers)
    }
}
$streamingBudgetTierCount = $streamingBudgetTiers.Count

$loopResults = @($results | Where-Object { $_.name -like "loop*_runtime_*" })
$loopFailCount = @($loopResults | Where-Object { -not [bool]$_.passed }).Count
$loopLeakHits = @($signatureHits | Where-Object {
    $_.file -like "runtime_loops*" -and ($_.rule -eq "leak" -or $_.rule -eq "invalid_free")
})

$qaStreamingSceneCount = 0
if ($null -ne $qaSummary -and $null -ne $qaSummary.results) {
    # Count what the runner actually executed, not path-shaped strings in its
    # source. QUARANTINED_SCENES deliberately contains streaming paths too;
    # source regexes therefore certify disabled scenes as enabled.
    $qaStreamingSceneCount = @($qaSummary.results | Where-Object {
        [string]$_.scene -like "res://scenes/qa/qa_stream*"
    }).Count
}

$issue897Ready = (
    (Test-ResultPassed -Results $results -Name "runtime_interactive_state") -and
    (Test-ResultPassed -Results $results -Name "runtime_engine_capabilities") -and
    (Test-ResultPassed -Results $results -Name "runtime_hlod_streaming_stress") -and
    (Test-ResultPassed -Results $results -Name "runtime_world_streaming_gate") -and
    ($runtimeHeadlessHits.Count -eq 0)
)

$issue900Ready = (
    ($loopResults.Count -gt 0) -and
    ($loopFailCount -eq 0) -and
    ($loopLeakHits.Count -eq 0)
)

$gpuStreamingRecord = Get-ResultByName -Results $results -Name "runtime_hlod_streaming_stress"
$gpuStreamingExitText = "MISSING"
if ($null -ne $gpuStreamingRecord) {
    $gpuStreamingExitText = [string]$gpuStreamingRecord.exit_code
}

$issue943Ready = (
    (Test-ResultPassed -Results $results -Name "runtime_hlod_streaming_stress") -and
    ($streamingBudgetTierCount -gt 0) -and
    $streamingBudgetBaselinePassed
)

$qaRecord = Get-ResultByName -Results $results -Name "qa_runner"
$qaExitText = "SKIPPED"
if ($qaPreparationFailed) { $qaExitText = "NOT_RUN_PREPARATION_FAILED" }
if ($null -ne $qaRecord) {
    $qaExitText = if ($null -ne $qaRecord.exit_code) { [string]$qaRecord.exit_code } else { "NOT_COMPLETED" }
}

$qaPassedCount = 0
$qaFailedCount = 0
if ($null -ne $qaSummary -and $null -ne $qaSummary.summary) {
    $qaPassedCount = [int]$qaSummary.summary.passed
    $qaFailedCount = [int]$qaSummary.summary.failed
}

# $null, not 0: without a result set "no failures" was not observed.
$qaFailuresExcludingStreamingVisualCount = $null
if ($null -ne $qaSummary -and $null -ne $qaSummary.results) {
    $qaFailuresExcludingStreamingVisualCount = @($qaSummary.results | Where-Object {
        (-not [bool]$_.passed) -and ($_.scene -ne $qaStreamingVisualScene)
    }).Count
}

$qaOnlyStreamingVisualFailure = (
    ($qaFailuresExcludingStreamingVisualCount -eq 0) -and
    $qaStreamingVisualPresent -and
    (-not $qaStreamingVisualPassed) -and
    (-not $qaStreamingVisualSkipped) -and
    (-not $qaStreamingVisualInfraFailure)
)

$qaRunnerPassed = $qaOutputsCurrent -and $qaResult.passed
$qaRunnerEffectivePass = (
    $qaRunnerPassed -or
    ((-not $qaStreamingVisualGateRequired) -and $qaOnlyStreamingVisualFailure)
)

$issue871Ready = (
    $qaRunnerEffectivePass -and
    ($qaFailuresExcludingStreamingVisualCount -eq 0) -and
    ($qaStreamingSceneCount -gt 0) -and
    $qaStreamingVisualPresent -and
    (-not $qaStreamingVisualSkipped) -and
    ($qaStreamingVisualPassed -or (-not $qaStreamingVisualGateRequired))
)

$painterlyToggle = Get-ResultByName -Results $results -Name "painterly_toggle_smoke"
$painterlyToggleExit = "SKIPPED"
if ($null -ne $painterlyToggle) { $painterlyToggleExit = [string]$painterlyToggle.exit_code }

# BEGIN painterly-refusal-evidence (815_ready; executed by tests/ci/test_production_readiness_enforcement.py)
# PR-11b-2: 815_ready is carried by the GPU painterly refusal proof (_run_painterly_refusal_proof() in
# tests/runtime/test_hlod_resident_main_view.gd), read from the streaming-gpu-ci runtime report by
# tests/ci/painterly_refusal_evidence.py. The toggle smoke above asserts nothing and carries no readiness.
# A missing, unreadable or incomplete report is false ("not run"); there is no default to true.
$painterlyRefusalEvidence = $null
try {
    $painterlyEvaluatorArgs = @()
    if ($PythonCommand.Count -gt 1) { $painterlyEvaluatorArgs += $PythonCommand[1..($PythonCommand.Count - 1)] }
    $painterlyEvaluatorArgs += @((Join-Path $Root "tests/ci/painterly_refusal_evidence.py"), $PainterlyRefusalReport)
    $painterlyEvaluatorOutput = @(& $PythonCommand[0] @painterlyEvaluatorArgs 2>$null)
    if ($LASTEXITCODE -eq 0 -and $painterlyEvaluatorOutput.Count -gt 0) {
        $painterlyRefusalEvidence = ($painterlyEvaluatorOutput[-1] | ConvertFrom-Json)
    }
} catch {
    $painterlyRefusalEvidence = $null
}
$painterlyRefusalStatus = "NOT_RUN (the evaluator produced no verdict)"
$painterlyRefusalReasons = @()
if ($null -ne $painterlyRefusalEvidence) {
    $painterlyRefusalReasons = @($painterlyRefusalEvidence.reasons)
    if ($painterlyRefusalEvidence.ready -eq $true) {
        $painterlyRefusalStatus = "PASS"
    } elseif ($painterlyRefusalEvidence.ran -eq $true) {
        $painterlyRefusalStatus = "FAIL"
    } else {
        $painterlyRefusalStatus = "NOT_RUN"
    }
}
$issue815Ready = (
    ($null -ne $painterlyRefusalEvidence) -and ($painterlyRefusalEvidence.ready -eq $true)
)
# END painterly-refusal-evidence

# #1164 / N-26: every readiness boolean this script computes feeds #902, the #943
# streaming budgets included. The module tests are not a term: they do not run in
# this job, and their own hosted jobs fail when a lane fails.
$issue902Ready = (
    $issue897Ready -and
    $issue900Ready -and
    $issue943Ready -and
    $issue871Ready -and
    $issue815Ready
)

$summaryObject = [ordered]@{
    timestamp_utc = (Get-Date).ToUniversalTime().ToString("o")
    commit = $commit
    godot_version = $godotVersion
    root = $Root
    godot_binary = $GodotBinary
    output_directory = $runDir
    runtime_loops = $RuntimeLoops
    signatures_total = $signatureHits.Count
    runtime_metrics = $runtimeMetrics
    qa_streaming_scene_count = $qaStreamingSceneCount
    qa_streaming_visual_scene = $qaStreamingVisualScene
    qa_streaming_visual_present = $qaStreamingVisualPresent
    qa_streaming_visual_passed = $qaStreamingVisualPassed
    qa_streaming_visual_skipped = $qaStreamingVisualSkipped
    qa_streaming_visual_infra_failure = $qaStreamingVisualInfraFailure
    qa_streaming_visual_gate_required = $qaStreamingVisualGateRequired
    qa_failures_excluding_streaming_visual = $qaFailuresExcludingStreamingVisualCount
    qa_only_streaming_visual_failure = $qaOnlyStreamingVisualFailure
    qa_runner_passed = $qaRunnerPassed
    qa_runner_effective_pass = $qaRunnerEffectivePass
    module_tests_status = $moduleTestsStatus
    module_tests_covered_by = $moduleTestsCoveredBy
    qa_preparation_status = $qaPreparationStatus
    qa_preparation_failed = $qaPreparationFailed
    qa_preparation_reason = $qaPreparationReason
    qa_invocation_attempted = $qaInvocationAttempted
    qa_actually_invoked = $qaActuallyInvoked
    issues = [ordered]@{
        "897_907_ready" = $issue897Ready
        "900_ready" = $issue900Ready
        "943_ready" = $issue943Ready
        "871_ready" = $issue871Ready
        "815_ready" = $issue815Ready
        "902_ready" = $issue902Ready
    }
    painterly_refusal_evidence = [ordered]@{
        status = $painterlyRefusalStatus
        report = $PainterlyRefusalReport
        commit = Get-ObjectPropertyValue -Object $painterlyRefusalEvidence -Name "commit"
        godot_version = Get-ObjectPropertyValue -Object $painterlyRefusalEvidence -Name "godot_version"
        reasons = $painterlyRefusalReasons
    }
    results = $results
}

($summaryObject | ConvertTo-Json -Depth 8) | Set-Content -LiteralPath (Join-Path $runDir "summary.json") -Encoding UTF8

$runtimeRows = @()
foreach ($runtimeScript in $runtimeScripts) {
    $record = Get-ResultByName -Results $results -Name $runtimeScript.name
    if ($null -eq $record) { continue }
    $runtimeRows += ("| {0} | {1} | {2} |" -f $runtimeScript.name, $record.exit_code, (Get-RelativePath -BasePath $Root -ChildPath $record.log_path))
}

$issue897Lines = @()
$issue897Lines += "# Evidence Update: #897 / #907"
$issue897Lines += ""
$issue897Lines += "- Commit: $commit"
$issue897Lines += "- Evidence folder: $(Get-RelativePath -BasePath $Root -ChildPath $runDir)"
$issue897Lines += ""
$issue897Lines += "## Runtime Matrix"
$issue897Lines += ""
$issue897Lines += "| Script | Exit Code | Log |"
$issue897Lines += "| --- | ---: | --- |"
$issue897Lines += $runtimeRows
$issue897Lines += @(
    "",
    "## Acceptance Checks",
    "",
    "- " + (Mark-Check (Test-ResultPassed -Results $results -Name "runtime_interactive_state")) + " test_interactive_state.gd passed.",
    "- " + (Mark-Check (Test-ResultPassed -Results $results -Name "runtime_engine_capabilities")) + " test_engine_capabilities.gd passed.",
    "- " + (Mark-Check (Test-ResultPassed -Results $results -Name "runtime_hlod_streaming_stress")) + " test_hlod_streaming_stress.gd passed.",
    "- " + (Mark-Check (Test-ResultPassed -Results $results -Name "runtime_world_streaming_gate")) + " test_world_streaming_gate.gd passed.",
    "- " + (Mark-Check ($runtimeHeadlessHits.Count -eq 0)) + " No [RUNTIME_SKIP] markers in runtime logs.",
    "",
    "## Signature Hits",
    "",
    "- Runtime [RUNTIME_SKIP] hits: " + $runtimeHeadlessHits.Count,
    "- Global signature hits file: " + (Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir "signature_hits.txt")),
    "",
    "## Suggested Status",
    "",
    "- " + (Mark-Check $issue897Ready) + " Ready to close #897/#907."
)

if ($runtimeMetrics.Contains("runtime_world_streaming_gate")) {
    $worldMetrics = $runtimeMetrics["runtime_world_streaming_gate"]
    $issue897Lines += @(
        "",
        "## World Streaming Metrics",
        "",
        "- frames: " + [string](Get-ObjectPropertyValue -Object $worldMetrics -Name "frames" -Default "not reported"),
        "- dark_frames: " + [string](Get-ObjectPropertyValue -Object $worldMetrics -Name "dark_frames" -Default "not reported"),
        "- pages_capacity: " + [string](Get-ObjectPropertyValue -Object $worldMetrics -Name "pages_capacity" -Default "not reported"),
        "- evicted_total: " + [string](Get-ObjectPropertyValue -Object $worldMetrics -Name "evicted_total" -Default "not reported"),
        "- payload_reads_total: " + [string](Get-ObjectPropertyValue -Object $worldMetrics -Name "payload_reads_total" -Default "not reported"),
        "- return_differing_pixels: " + [string](Get-ObjectPropertyValue -Object $worldMetrics -Name "return_differing_pixels" -Default "not reported"),
        "- renderer_visible_splats_max: " + [string](Get-ObjectPropertyValue -Object $worldMetrics -Name "renderer_visible_splats_max" -Default "not reported"),
        "- renderer_data_source: " + [string](Get-ObjectPropertyValue -Object $worldMetrics -Name "renderer_data_source" -Default "not reported")
    )
}

Write-MarkdownFile -Path (Join-Path $runDir "issue_897_907.md") -Lines $issue897Lines

$loopRows = @()
foreach ($loopRecord in $loopResults) {
    $loopRows += ("| {0} | {1} | {2} |" -f $loopRecord.name, $loopRecord.exit_code, (Get-RelativePath -BasePath $Root -ChildPath $loopRecord.log_path))
}

$issue900Lines = @(
    "# Evidence Update: #900",
    "",
    "- Commit: $commit",
    "- Runtime loop count: $RuntimeLoops",
    "- Evidence folder: " + (Get-RelativePath -BasePath $Root -ChildPath $runDir),
    "",
    "## Runtime Loop Results",
    "",
    "| Run | Exit Code | Log |",
    "| --- | ---: | --- |"
)
$issue900Lines += $loopRows
$issue900Lines += @(
    "",
    "## Lifetime / Leak Checks",
    "",
    "- " + (Mark-Check ($loopFailCount -eq 0)) + " No runtime loop command failures.",
    "- " + (Mark-Check ($loopLeakHits.Count -eq 0)) + " No leak/invalid-free signature hits in runtime_loops logs.",
    "- Loop leak/invalid-free hit count: " + $loopLeakHits.Count,
    "",
    "## Suggested Status",
    "",
    "- " + (Mark-Check $issue900Ready) + " Ready to close #900."
)
Write-MarkdownFile -Path (Join-Path $runDir "issue_900.md") -Lines $issue900Lines

$issue943Lines = @(
    "# Evidence Update: #943",
    "",
    "- Commit: $commit",
    "- Evidence folder: " + (Get-RelativePath -BasePath $Root -ChildPath $runDir),
    "",
    "## Streaming Scale Budget Metrics",
    "",
    "- Runtime script exit code: " + $gpuStreamingExitText,
    "- Baseline tier: " + ($(if ([string]::IsNullOrWhiteSpace($streamingBudgetBaselineTier)) { "unknown" } else { $streamingBudgetBaselineTier })),
    "- Baseline passed: " + $streamingBudgetBaselinePassed,
    "- Tier count: " + $streamingBudgetTierCount,
    "",
    "| Tier | Size | Enforced | Within Budget | Source Data | Sort Evidence | Fallback Status | First Visible (ms) | Residency Ratio | Frame P95 (ms) | Fallback Rate |",
    "| --- | ---: | --- | --- | --- | --- | --- | ---: | ---: | ---: | ---: |"
)

if ($streamingBudgetTierCount -gt 0) {
    foreach ($tier in $streamingBudgetTiers) {
        $tierName = [string](Get-ObjectPropertyValue -Object $tier -Name "name" -Default "unknown")
        $tierSize = [int](Get-ObjectPropertyValue -Object $tier -Name "dataset_size" -Default 0)
        $tierEnforce = [bool](Get-ObjectPropertyValue -Object $tier -Name "enforce" -Default $false)
        $tierWithin = [bool](Get-ObjectPropertyValue -Object $tier -Name "within_budget" -Default $false)
        $sourceStatus = "unknown"
        $sourceDataStatus = Get-ObjectPropertyValue -Object $tier -Name "source_data_status"
        if (-not [string]::IsNullOrWhiteSpace([string]$sourceDataStatus)) {
            $sourceStatus = [string]$sourceDataStatus
        } else {
            $sourceDataAvailable = Get-ObjectPropertyValue -Object $tier -Name "source_data_available"
            if ($null -ne $sourceDataAvailable) {
                $sourceStatus = if ([bool]$sourceDataAvailable) { "available" } else { "missing" }
            }
        }
        $sortEvidenceStatus = "unknown"
        $sortEvidenceProperty = Get-ObjectPropertyValue -Object $tier -Name "sort_evidence_status"
        if (-not [string]::IsNullOrWhiteSpace([string]$sortEvidenceProperty)) {
            $sortEvidenceStatus = [string]$sortEvidenceProperty
        } else {
            $sortEvidenceAvailable = Get-ObjectPropertyValue -Object $tier -Name "sort_evidence_available"
            if ($null -ne $sortEvidenceAvailable) {
                $sortEvidenceStatus = if ([bool]$sortEvidenceAvailable) { "available" } else { "missing" }
            }
        }
        $fallbackStatus = "unknown"
        $fallbackRateStatus = Get-ObjectPropertyValue -Object $tier -Name "fallback_rate_status"
        if (-not [string]::IsNullOrWhiteSpace([string]$fallbackRateStatus)) {
            $fallbackStatus = [string]$fallbackRateStatus
        } else {
            $fallbackRateAvailable = Get-ObjectPropertyValue -Object $tier -Name "fallback_rate_available"
            if ($null -ne $fallbackRateAvailable) {
                $fallbackStatus = if ([bool]$fallbackRateAvailable) { "available" } else { "missing" }
            }
        }
        $firstVisibleText = "n/a"
        $firstVisibleMs = Get-ObjectPropertyValue -Object $tier -Name "first_visible_ms"
        if ($null -ne $firstVisibleMs -and [double]$firstVisibleMs -ge 0.0) {
            $firstVisibleText = "{0:N2}" -f [double]$firstVisibleMs
        }
        $residencyText = "{0:N3}" -f [double](Get-ObjectPropertyValue -Object $tier -Name "residency_ratio" -Default 0.0)
        $frameP95Text = "{0:N2}" -f [double](Get-ObjectPropertyValue -Object $tier -Name "frame_p95_ms" -Default 0.0)
        $fallbackText = "n/a"
        $fallbackRate = Get-ObjectPropertyValue -Object $tier -Name "fallback_rate"
        if ($null -ne $fallbackRate) {
            $fallbackText = "{0:N3}" -f [double]$fallbackRate
        }
        $issue943Lines += ("| {0} | {1} | {2} | {3} | {4} | {5} | {6} | {7} | {8} | {9} | {10} |" -f
            $tierName, $tierSize, $tierEnforce, $tierWithin, $sourceStatus, $sortEvidenceStatus, $fallbackStatus, $firstVisibleText, $residencyText, $frameP95Text, $fallbackText)
    }
} else {
    $issue943Lines += "| (missing) | 0 | false | false | n/a | n/a | n/a | n/a | n/a | n/a | n/a |"
}

$issue943Lines += @(
    "",
    "## Acceptance Checks",
    "",
    "- " + (Mark-Check (Test-ResultPassed -Results $results -Name "runtime_hlod_streaming_stress")) + " runtime_hlod_streaming_stress script passed.",
    "- " + (Mark-Check ($streamingBudgetTierCount -gt 0)) + " Streaming tier metrics emitted.",
    "- " + (Mark-Check $streamingBudgetBaselinePassed) + " Baseline tier budget passed.",
    "",
    "## Suggested Status",
    "",
    "- " + (Mark-Check $issue943Ready) + " Ready to close #943."
)
Write-MarkdownFile -Path (Join-Path $runDir "issue_943.md") -Lines $issue943Lines

$issue871Lines = @(
    "# Evidence Update: #871",
    "",
    "- Commit: $commit",
    "- Evidence folder: " + (Get-RelativePath -BasePath $Root -ChildPath $runDir),
    "",
    "## QA Runner",
    "",
    "- Exit code: $qaExitText",
    "- Preparation: $qaPreparationStatus $qaPreparationReason",
    "- Log: " + ($(if ($qaInvocationAttempted) { Get-RelativePath -BasePath $Root -ChildPath $qaLogPath } else { "NOT_RUN" })),
    "- QA results JSON: " + ($(if ($qaOutputsCurrent) { Get-RelativePath -BasePath $Root -ChildPath $qaResultsPath } else { "NOT_RUN" })),
    "- QA summary (passed/failed): " + ($(if ($null -ne $qaSummary) { "$qaPassedCount / $qaFailedCount" } else { "NOT_RUN" })),
    "- QA non-streaming failed scene count: " + ($(if ($null -ne $qaFailuresExcludingStreamingVisualCount) { $qaFailuresExcludingStreamingVisualCount } else { "NOT_RUN" })),
    "- Executed streaming QA scenes in runner: $qaStreamingSceneCount",
    "- Streaming visual smoke scene: $qaStreamingVisualScene",
    "- Streaming visual smoke present in results: $qaStreamingVisualPresent",
    "- Streaming visual smoke passed: $qaStreamingVisualPassed",
    "- Streaming visual smoke skipped: $qaStreamingVisualSkipped",
    "- Streaming visual smoke infra/setup failure: $qaStreamingVisualInfraFailure",
    "- Streaming visual smoke message: $qaStreamingVisualMessage",
    "- Streaming visual pass required for readiness: $qaStreamingVisualGateRequired",
    "- QA runner effective pass: $qaRunnerEffectivePass",
    "",
    "## Acceptance Checks",
    "",
    "- " + (Mark-Check $qaRunnerPassed) + " QA runner command passed.",
    "- " + (Mark-Check $qaRunnerEffectivePass) + " QA runner effective pass.",
    "- " + (Mark-Check ($qaFailuresExcludingStreamingVisualCount -eq 0)) + " QA result set contains zero non-streaming failures.",
    "- " + (Mark-Check ($qaStreamingSceneCount -gt 0)) + " Streaming QA scenes were executed by qa_test_runner.gd.",
    "- " + (Mark-Check $qaStreamingVisualPresent) + " qa_stream_visual_smoke.tscn appears in QA results.",
    "- " + (Mark-Check ($qaStreamingVisualPassed -or (-not $qaStreamingVisualGateRequired))) + " qa_stream_visual_smoke.tscn pass is " + ($(if ($qaStreamingVisualGateRequired) { "required" } else { "waived temporarily" })) + ".",
    "- " + (Mark-Check ($qaStreamingVisualPresent -and (-not $qaStreamingVisualSkipped))) + " qa_stream_visual_smoke.tscn was not skipped.",
    "- " + (Mark-Check ($qaStreamingVisualPresent -and (-not $qaStreamingVisualInfraFailure))) + " qa_stream_visual_smoke.tscn did not fail due to test infra/setup issues (missing scene/load/instantiate/test node).",
    "",
    "## Suggested Status",
    "",
    "- " + (Mark-Check $issue871Ready) + " Ready to close #871."
)
Write-MarkdownFile -Path (Join-Path $runDir "issue_871.md") -Lines $issue871Lines

$issue815Lines = @(
    "# Evidence Update: #815",
    "",
    "- Commit: $commit",
    "- Evidence folder: " + (Get-RelativePath -BasePath $Root -ChildPath $runDir),
    "",
    "## Painterly Validation",
    "",
    "| Check | Exit Code | Log |",
    "| --- | ---: | --- |",
    "| painterly_toggle_smoke | $painterlyToggleExit | " + (Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir "painterly_toggle_smoke.log")) + " |",
    "",
    "## Acceptance Checks",
    "",
    "- " + (Mark-Check $issue815Ready) + " GPU painterly refusal proof (Resident HLOD Main View, all three scenes): $painterlyRefusalStatus.",
    "- Toggle smoke (prints only, asserts nothing, carries no readiness): exit $painterlyToggleExit.",
    "- [ ] Painterly on/off performance benchmark artifact attached (not produced by this script).",
    "",
    "## Suggested Status",
    "",
    "- " + (Mark-Check $issue815Ready) + " Core painterly stability gate satisfied."
)
Write-MarkdownFile -Path (Join-Path $runDir "issue_815.md") -Lines $issue815Lines

$issue902Lines = @(
    "# Evidence Update: #902",
    "",
    "- Commit: $commit",
    "- Evidence folder: " + (Get-RelativePath -BasePath $Root -ChildPath $runDir),
    "",
    "## Lane Status",
    "",
    "- Module tests (run_module_tests.py): $moduleTestsStatus, covered by $moduleTestsCoveredBy.",
    "- " + (Mark-Check $issue897Ready) + " Runtime gate (#897/#907) ready.",
    "- " + (Mark-Check $issue900Ready) + " RID ownership lifetime gate (#900) ready.",
    "- " + (Mark-Check $issue943Ready) + " Streaming scale budgets (#943) ready.",
    "- " + (Mark-Check $issue871Ready) + " Tile/visual artifact QA gate (#871) ready.",
    "- " + (Mark-Check $issue815Ready) + " Painterly audit stability gate (#815) ready.",
    "",
    "## Suggested Status",
    "",
    "- " + (Mark-Check $issue902Ready) + " Sprint board can close.",
    "- " + (Mark-Check $issue902Ready) + " Remaining blockers are documented in issue markdown files under " + (Get-RelativePath -BasePath $Root -ChildPath $runDir) + "."
)
Write-MarkdownFile -Path (Join-Path $runDir "issue_902.md") -Lines $issue902Lines

$summaryLines = @(
    "# Production Evidence Summary",
    "",
    "- Commit: $commit",
    "- Run directory: " + (Get-RelativePath -BasePath $Root -ChildPath $runDir),
    "- Summary JSON: " + (Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir "summary.json")),
    "- Signature hits: " + (Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir "signature_hits.txt")),
    "",
    "## Issue Markdown Outputs",
    "",
    "- issue_897_907.md",
    "- issue_900.md",
    "- issue_943.md",
    "- issue_871.md",
    "- issue_815.md",
    "- issue_902.md"
)
Write-MarkdownFile -Path (Join-Path $runDir "README.md") -Lines $summaryLines

Write-Host ""
Write-Host "Evidence collection finished."
Write-Host "Summary: $(Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir 'README.md'))"
Write-Host "Issue drafts:"
Write-Host "  - $(Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir 'issue_897_907.md'))"
Write-Host "  - $(Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir 'issue_900.md'))"
Write-Host "  - $(Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir 'issue_943.md'))"
Write-Host "  - $(Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir 'issue_871.md'))"
Write-Host "  - $(Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir 'issue_815.md'))"
Write-Host "  - $(Get-RelativePath -BasePath $Root -ChildPath (Join-Path $runDir 'issue_902.md'))"

if ($qaPreparationFailed) {
    Write-Host "QA preparation failed; QA was not run. $qaPreparationReason"
    exit 1
}

# #1164 / N-26: the step used to end with "Evidence collection completed." and
# whatever $LASTEXITCODE the last native command happened to leave behind, so a
# failed sub-command other than the last one could not fail the step. Exit
# explicitly: non-zero when any recorded sub-command did not pass.
$failedCommands = @($results | Where-Object { -not [bool]$_.passed })
if ($failedCommands.Count -gt 0) {
    Write-Host ""
    Write-Host ("Evidence collection FAILED: {0} of {1} recorded sub-command(s) did not pass:" -f $failedCommands.Count, $results.Count)
    foreach ($failed in $failedCommands) {
        Write-Host ("  - {0} (exit {1}; log {2})" -f $failed.name, $failed.exit_code, (Get-RelativePath -BasePath $Root -ChildPath $failed.log_path))
    }
    exit 1
}
Write-Host "Evidence collection completed: all $($results.Count) recorded sub-command(s) passed."
exit 0
