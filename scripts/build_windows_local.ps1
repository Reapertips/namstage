# Local incremental Windows x64 build + test + Inno Setup installer script for NamStage.
# Runs inside the "Windows REAPER" UTM VM (invoked via `scripts/build_windows_utm.sh` or directly).

param(
    [string]$SourceTar = "C:\Windows\Temp\namstage_src_1012.tar.gz",
    [string]$WorkRoot = "C:\NamStageBuild",
    [string]$Tone3000ClientId = "",
    [string]$RunId = "",
    [switch]$SkipTests,
    [switch]$CleanBuild
)

$ErrorActionPreference = "Stop"

$LogPath = "C:\Windows\Temp\namstage_win_build.log"
$DonePath = "C:\Windows\Temp\namstage_win_build.done"
$StatusPath = "C:\Windows\Temp\namstage_win_build_status.txt"
$OutInstallerPath = "C:\Windows\Temp\namstage_win_installer.exe"
$OutZipPath = "C:\Windows\Temp\namstage_win_portable.zip"
$OutMetaPath = "C:\Windows\Temp\namstage_win_meta.txt"

Remove-Item -Force -ErrorAction SilentlyContinue $LogPath, $DonePath, $StatusPath, $OutInstallerPath, $OutZipPath, $OutMetaPath

function Write-Log {
    param([string]$Message)
    $ts = Get-Date -Format "yyyy-MM-dd HH:mm:ss"
    $line = "[$ts] $Message"
    Write-Host $line
    Add-Content -Path $LogPath -Value $line -Encoding UTF8
}

function Invoke-Logged {
    param(
        [string]$FilePath,
        [string[]]$ArgumentList
    )
    Write-Log "RUN: $FilePath $($ArgumentList -join ' ')"
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        & $FilePath @ArgumentList 2>&1 | ForEach-Object {
            Add-Content -Path $LogPath -Value "$_" -Encoding UTF8
        }
        $rc = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if ($rc -ne 0) {
        throw "Command failed with exit code ${rc}: $FilePath"
    }
}

try {
    $SrcDir = Join-Path $WorkRoot "src"
    $BuildDir = Join-Path $WorkRoot "build"
    $DepsDir = Join-Path $WorkRoot "deps"
    $ToolsDir = Join-Path $WorkRoot "tools"
    $StageDir = Join-Path $WorkRoot "stage_extract"

    New-Item -ItemType Directory -Force -Path $WorkRoot, $SrcDir, $BuildDir, $DepsDir, $ToolsDir | Out-Null

    # Resolve tools even under Session 0 / SYSTEM minimal PATH
    $cmakeExe = @(
        "C:\Program Files\CMake\bin\cmake.exe",
        "C:\Program Files (x86)\CMake\bin\cmake.exe"
    ) | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $cmakeExe) {
        $c = Get-Command cmake -ErrorAction SilentlyContinue
        if ($c) { $cmakeExe = $c.Source }
    }
    if (-not $cmakeExe) {
        Write-Log "MISSING_TOOLCHAIN: CMake not found."
        Set-Content -Path $StatusPath -Value "MISSING_TOOLCHAIN" -Encoding ASCII
        exit 2
    }

    $isccExe = @(
        "C:\Program Files (x86)\Inno Setup 6\ISCC.exe",
        "C:\Program Files\Inno Setup 6\ISCC.exe"
    ) | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $isccExe) {
        Write-Log "MISSING_TOOLCHAIN: Inno Setup ISCC.exe not found."
        Set-Content -Path $StatusPath -Value "MISSING_TOOLCHAIN" -Encoding ASCII
        exit 2
    }

    $vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsPath = if (Test-Path $vswhere) { & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath } else { $null }
    if (-not $vsPath) {
        Write-Log "MISSING_TOOLCHAIN: Visual Studio C++ Build Tools (MSVC x64) not found."
        Set-Content -Path $StatusPath -Value "MISSING_TOOLCHAIN" -Encoding ASCII
        exit 2
    }

    # Ensure Git and Python 3 are on PATH for FetchContent and asset embedding
    $extraDirs = @(
        "C:\Program Files\Git\cmd",
        "C:\Program Files\Git\bin",
        "C:\Python312",
        "C:\Program Files\Python312",
        "C:\Program Files\Python313",
        "C:\Program Files\Python311"
    )
    foreach ($gd in $extraDirs) {
        if ((Test-Path $gd) -and ($env:PATH -notlike "*$gd*")) {
            $env:PATH = "$gd;$env:PATH"
        }
    }
    $pyExe = @("C:\Python312\python.exe", "C:\Program Files\Python312\python.exe", "C:\Program Files\Python313\python.exe", "C:\Program Files\Python311\python.exe") |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $pyExe) {
        $p = Get-Command python -ErrorAction SilentlyContinue
        if ($p -and $p.Source -notlike "*WindowsApps*") { $pyExe = $p.Source }
    }
    if (-not $pyExe) {
        Write-Log "MISSING_TOOLCHAIN: Python 3 not found."
        Set-Content -Path $StatusPath -Value "MISSING_TOOLCHAIN" -Encoding ASCII
        exit 2
    }

    if (Test-Path $SourceTar) {
        Write-Log "Syncing source archive into $SrcDir (preserving timestamps for incremental builds)..."
        if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
        New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

        Invoke-Logged "tar.exe" @("-xzf", $SourceTar, "-C", $StageDir)

        # robocopy /MIR copies only changed files so MSVC incremental builds stay fast
        Write-Log "Mirroring changed source files via robocopy..."
        & robocopy.exe $StageDir $SrcDir /MIR /NFL /NDL /NJH /NJS /NP /R:2 /W:1 2>&1 | ForEach-Object {
            Add-Content -Path $LogPath -Value $_ -Encoding UTF8
        }
        # robocopy exit codes 0-7 indicate success
        if ($LASTEXITCODE -gt 7) {
            throw "robocopy failed with exit code $LASTEXITCODE"
        }
        Remove-Item -Recurse -Force $StageDir
    }
    elseif (-not (Test-Path (Join-Path $SrcDir "CMakeLists.txt"))) {
        throw "No source tarball at $SourceTar and no existing source in $SrcDir."
    }

    if ($CleanBuild -and (Test-Path $BuildDir)) {
        Write-Log "CleanBuild requested: removing $BuildDir..."
        Remove-Item -Recurse -Force $BuildDir
        New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
    }

    if ($Tone3000ClientId) {
        $env:TIPRIG_TONE3000_CLIENT_ID = $Tone3000ClientId
        Write-Log "TIPRIG_TONE3000_CLIENT_ID provided."
    }

    Push-Location $SrcDir
    try {
        $cmakeText = Get-Content -Raw "CMakeLists.txt"
        if ($cmakeText -notmatch 'project\s*\(\s*RT_Amp\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
            throw "Could not parse project(RT_Amp VERSION ...) from CMakeLists.txt"
        }
        $appVersion = $Matches[1]
        Write-Log "Building NamStage v$appVersion (Windows x64 Release)..."

        # Configure CMake (re-uses persistent deps cache in $DepsDir)
        Invoke-Logged $cmakeExe @(
            "-S", $SrcDir,
            "-B", $BuildDir,
            "-A", "x64",
            "-DPython3_EXECUTABLE=$pyExe",
            "-DFETCHCONTENT_BASE_DIR=$DepsDir"
        )

        # Build Release targets
        $targets = @("rt_amp_clap", "rt_amp_vst3", "tiprig_standalone", "namstage_vst3_scanner")
        if (-not $SkipTests) {
            $targets += @("rt_amp_dep_smoke", "rt_amp_dsp_tests", "rt_amp_looper_tests")
        }
        Invoke-Logged $cmakeExe (@("--build", $BuildDir, "--config", "Release", "--target") + $targets + @("--", "/m"))

        if (-not $SkipTests) {
            Write-Log "Running dependency smoke test..."
            Invoke-Logged (Join-Path $BuildDir "Release\rt_amp_dep_smoke.exe") @()

            Write-Log "Running embedded DSP & asset unit tests..."
            Invoke-Logged (Join-Path $BuildDir "Release\rt_amp_dsp_tests.exe") @()

            Write-Log "Running Looper DSP & WAV export unit tests..."
            Invoke-Logged (Join-Path $BuildDir "Release\rt_amp_looper_tests.exe") @()

            Write-Log "Running clap-validator..."
            $cvDir = Join-Path $ToolsDir "clap-validator-0.4.1"
            $cvExe = Get-ChildItem -Path $cvDir -Filter "clap-validator.exe" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName
            if (-not $cvExe) {
                New-Item -ItemType Directory -Force -Path $cvDir | Out-Null
                $cvZip = Join-Path $ToolsDir "cv.zip"
                Invoke-WebRequest -Uri "https://github.com/free-audio/clap-validator/releases/download/0.4.1/clap-validator-0.4.1-127-g152b982-windows.zip" -OutFile $cvZip
                Expand-Archive -Path $cvZip -DestinationPath $cvDir -Force
                Remove-Item -Force -ErrorAction SilentlyContinue $cvZip
                $cvExe = Get-ChildItem -Path $cvDir -Filter "clap-validator.exe" -Recurse | Select-Object -First 1 -ExpandProperty FullName
            }
            $clap = Get-ChildItem -Path (Join-Path $BuildDir "artifacts") -Filter "NamStage.clap" -Recurse | Select-Object -First 1 -ExpandProperty FullName
            Invoke-Logged $cvExe @("validate", "-j", "2", "-x", "^(preset-discovery-(crawl|load)|param-default-values|param-fuzz-(basic|bounds))$", $clap)
            # Run heavy 50-iteration NAM/IR fuzz tests in-process to avoid the 45s child-process timeout under x64 emulation
            Invoke-Logged $cvExe @("validate", "--in-process", "-t", "^param-fuzz-(basic|bounds)$", $clap)
        } else {
            Write-Log "Skipping tests (-SkipTests)."
        }

        # Stage dist\windows inside $SrcDir so installer\windows\NamStage.iss finds everything
        $distWin = Join-Path $SrcDir "dist\windows"
        if (Test-Path $distWin) { Remove-Item -Recurse -Force $distWin }
        New-Item -ItemType Directory -Force -Path $distWin | Out-Null

        $vst3 = Get-ChildItem -Path (Join-Path $BuildDir "artifacts") -Filter "NamStage.vst3" -Recurse | Select-Object -First 1
        $clap = Get-ChildItem -Path (Join-Path $BuildDir "artifacts") -Filter "NamStage.clap" -Recurse | Select-Object -First 1
        $exe = Get-ChildItem -Path (Join-Path $BuildDir "artifacts"), (Join-Path $BuildDir "Release") -Filter "NamStage.exe" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1
        $scanner = Get-ChildItem -Path (Join-Path $BuildDir "artifacts"), (Join-Path $BuildDir "Release") -Filter "namstage_vst3_scanner.exe" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1

        if (-not $vst3) { throw "Missing NamStage.vst3 in build\artifacts" }
        if (-not $clap) { throw "Missing NamStage.clap in build\artifacts" }
        if (-not $exe) { throw "Missing NamStage.exe in build\artifacts or build\Release" }
        if (-not $scanner) { throw "Missing namstage_vst3_scanner.exe in build\artifacts or build\Release" }

        Copy-Item -Path $vst3.FullName -Destination (Join-Path $distWin "NamStage.vst3") -Recurse -Force
        Copy-Item -Path $clap.FullName -Destination (Join-Path $distWin "NamStage.clap") -Force
        Copy-Item -Path $exe.FullName -Destination (Join-Path $distWin "NamStage.exe") -Force
        Copy-Item -Path $scanner.FullName -Destination (Join-Path $distWin "namstage_vst3_scanner.exe") -Force
        # Also bundle scanner inside NamStage.vst3\Contents\Helpers so VST3 works even in portable installs
        $vst3Helpers = Join-Path $distWin "NamStage.vst3\Contents\Helpers"
        New-Item -ItemType Directory -Force -Path $vst3Helpers | Out-Null
        Copy-Item -Path $scanner.FullName -Destination (Join-Path $vst3Helpers "namstage_vst3_scanner.exe") -Force

        # Include mandatory license, EULA, third-party notices, User Guide PDF, and README in portable zip
        if (Test-Path "docs\NamStage User Guide.pdf") {
            Copy-Item -Path "docs\NamStage User Guide.pdf" -Destination (Join-Path $distWin "NamStage User Guide.pdf") -Force
        }
        Copy-Item -Path "LICENSE" -Destination (Join-Path $distWin "LICENSE") -Force
        Copy-Item -Path "EULA.txt" -Destination (Join-Path $distWin "EULA.txt") -Force
        Copy-Item -Path "THIRD_PARTY_NOTICES.md" -Destination (Join-Path $distWin "THIRD_PARTY_NOTICES.md") -Force
        Copy-Item -Path "assets\ASSETS_LICENSES.md" -Destination (Join-Path $distWin "ASSETS_LICENSES.md") -Force
        if (Test-Path "installer\windows\README.txt.in") {
            $readmeText = (Get-Content -Raw "installer\windows\README.txt.in").Replace("@VERSION@", $appVersion)
            [System.IO.File]::WriteAllText((Join-Path $distWin "README.txt"), $readmeText, (New-Object System.Text.UTF8Encoding($false)))
        }

        # Package portable zip before adding the installer exe
        Write-Log "Creating portable zip..."
        Compress-Archive -Path (Join-Path $distWin "*") -DestinationPath $OutZipPath -Force

        # Build Inno Setup installer
        Write-Log "Building Windows Installer (Inno Setup)..."
        Invoke-Logged $isccExe @("/DAppVersion=$appVersion", "installer\windows\NamStage.iss")

        $installer = Join-Path $distWin "NamStage-Setup-$appVersion-x64.exe"
        if (-not (Test-Path $installer)) { throw "Missing expected installer at $installer" }

        Copy-Item -Path $installer -Destination $OutInstallerPath -Force
        Set-Content -Path $OutMetaPath -Value "VERSION=$appVersion" -Encoding ASCII

        $sizeMB = [math]::Round((Get-Item $OutInstallerPath).Length / 1MB, 2)
        Write-Log "SUCCESS: NamStage-Setup-$appVersion-x64.exe ($sizeMB MB) ready."
        Set-Content -Path $StatusPath -Value "OK" -Encoding ASCII
    }
    finally {
        Pop-Location
    }
}
catch {
    Write-Log "ERROR: $($_.Exception.Message)"
    Set-Content -Path $StatusPath -Value "FAILED: $($_.Exception.Message)" -Encoding ASCII
    exit 1
}
finally {
    $doneVal = if ($RunId) { $RunId } else { Get-Date -Format "o" }
    Set-Content -Path $DonePath -Value $doneVal -Encoding ASCII
}
