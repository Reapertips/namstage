# One-time setup script for the "Windows REAPER" UTM VM (Windows 11 ARM64 / x64).
# Installs Visual Studio 2022 Build Tools (MSVC C++ x64), CMake, Git, and Inno Setup 6.
# Works reliably under NT AUTHORITY\SYSTEM (utmctl exec / Session 0) via direct official HTTPS installers.
# Can be run interactively in PowerShell (Admin) or via `scripts/build_windows_utm.sh --setup`.

param(
    [string]$RunId = ""
)

$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$ProgressPreference = "SilentlyContinue"

$LogPath = "C:\Windows\Temp\namstage_vm_setup.log"
$DonePath = "C:\Windows\Temp\namstage_vm_setup.done"
$StatusPath = "C:\Windows\Temp\namstage_vm_setup_status.txt"
$DlDir = "C:\Windows\Temp\namstage_setup_dl"

Remove-Item -Force -ErrorAction SilentlyContinue $LogPath, $DonePath, $StatusPath

function Write-Log {
    param([string]$Message)
    $ts = Get-Date -Format "yyyy-MM-dd HH:mm:ss"
    $line = "[$ts] $Message"
    Write-Host $line
    Add-Content -Path $LogPath -Value $line -Encoding ASCII
}

function Download-File {
    param([string]$Url, [string]$OutFile)
    Write-Log "Downloading $Url -> $OutFile"
    Invoke-WebRequest -Uri $Url -OutFile $OutFile -UseBasicParsing
    if (-not (Test-Path $OutFile) -or (Get-Item $OutFile).Length -lt 100000) {
        throw "Download failed or truncated: $Url"
    }
}

try {
    Write-Log "Starting NamStage Windows VM toolchain setup (whoami=$(whoami), arch=$env:PROCESSOR_ARCHITECTURE)..."
    New-Item -ItemType Directory -Force -Path "C:\NamStageBuild\src", "C:\NamStageBuild\build", "C:\NamStageBuild\deps", "C:\NamStageBuild\tools", $DlDir | Out-Null

    # 1. CMake 3.31.6 (x64)
    $cmakeExe = @("C:\Program Files\CMake\bin\cmake.exe", "C:\Program Files (x86)\CMake\bin\cmake.exe") |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $cmakeExe) {
        $msi = Join-Path $DlDir "cmake-3.31.6-windows-x86_64.msi"
        Download-File "https://github.com/Kitware/CMake/releases/download/v3.31.6/cmake-3.31.6-windows-x86_64.msi" $msi
        Write-Log "Installing CMake silently..."
        $p = Start-Process -FilePath "msiexec.exe" -ArgumentList @("/i", "`"$msi`"", "/qn", "/norestart", "ADD_CMAKE_TO_PATH=System") -Wait -PassThru
        Write-Log "CMake installer exit code: $($p.ExitCode)"
        if ($p.ExitCode -ne 0 -and $p.ExitCode -ne 3010) { throw "CMake install failed ($($p.ExitCode))" }
        Remove-Item -Force -ErrorAction SilentlyContinue $msi
    } else {
        Write-Log "CMake already installed: $cmakeExe"
    }

    # 2. Git for Windows (x64)
    if (-not (Test-Path "C:\Program Files\Git\cmd\git.exe")) {
        $gitExe = Join-Path $DlDir "Git-2.49.0-64-bit.exe"
        Download-File "https://github.com/git-for-windows/git/releases/download/v2.49.0.windows.1/Git-2.49.0-64-bit.exe" $gitExe
        Write-Log "Installing Git silently..."
        $p = Start-Process -FilePath $gitExe -ArgumentList @("/VERYSILENT", "/NORESTART", "/NOCANCEL", "/SP-", "/CLOSEAPPLICATIONS") -Wait -PassThru
        Write-Log "Git installer exit code: $($p.ExitCode)"
        if ($p.ExitCode -ne 0 -and $p.ExitCode -ne 3010) { throw "Git install failed ($($p.ExitCode))" }
        Remove-Item -Force -ErrorAction SilentlyContinue $gitExe
    } else {
        Write-Log "Git already installed."
    }

    # 3. Inno Setup 6.4.2
    $isccExe = @("C:\Program Files (x86)\Inno Setup 6\ISCC.exe", "C:\Program Files\Inno Setup 6\ISCC.exe") |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $isccExe) {
        $isExe = Join-Path $DlDir "innosetup-6.4.2.exe"
        Download-File "https://github.com/jrsoftware/issrc/releases/download/is-6_4_2/innosetup-6.4.2.exe" $isExe
        Write-Log "Installing Inno Setup 6 silently..."
        $p = Start-Process -FilePath $isExe -ArgumentList @("/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/ALLUSERS") -Wait -PassThru
        Write-Log "Inno Setup installer exit code: $($p.ExitCode)"
        if ($p.ExitCode -ne 0 -and $p.ExitCode -ne 3010) { throw "Inno Setup install failed ($($p.ExitCode))" }
        Remove-Item -Force -ErrorAction SilentlyContinue $isExe
    } else {
        Write-Log "Inno Setup already installed: $isccExe"
    }

    # 3b. Python 3.12 embeddable (required by CMake bin2c.py asset embedding)
    $pyExe = @("C:\Python312\python.exe", "C:\Program Files\Python312\python.exe", "C:\Program Files\Python313\python.exe") |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $pyExe) {
        $pyZip = Join-Path $DlDir "python-3.12.9-embed-amd64.zip"
        Download-File "https://www.python.org/ftp/python/3.12.9/python-3.12.9-embed-amd64.zip" $pyZip
        Write-Log "Extracting Python 3.12 embeddable to C:\Python312..."
        New-Item -ItemType Directory -Force -Path "C:\Python312" | Out-Null
        Expand-Archive -Path $pyZip -DestinationPath "C:\Python312" -Force
        Remove-Item -Force -ErrorAction SilentlyContinue $pyZip
    } else {
        Write-Log "Python already installed: $pyExe"
    }

    # 4. Visual Studio 2022 Build Tools (MSVC C++ x86/x64 + Windows SDK)
    $vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsPath = if (Test-Path $vswhere) {
        & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    } else { $null }
    if (-not $vsPath) {
        $vsExe = Join-Path $DlDir "vs_buildtools.exe"
        Download-File "https://aka.ms/vs/17/release/vs_buildtools.exe" $vsExe
        Write-Log "Installing Visual Studio 2022 Build Tools (MSVC x64 + Windows SDK; takes ~5-10 min)..."
        $vsArgs = @(
            "--wait", "--quiet", "--norestart", "--nocache",
            "--add", "Microsoft.VisualStudio.Workload.VCTools",
            "--add", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "--includeRecommended"
        )
        $p = Start-Process -FilePath $vsExe -ArgumentList $vsArgs -Wait -PassThru
        Write-Log "VS Build Tools exit code: $($p.ExitCode)"
        if ($p.ExitCode -ne 0 -and $p.ExitCode -ne 3010) { throw "VS Build Tools install failed ($($p.ExitCode))" }
        Remove-Item -Force -ErrorAction SilentlyContinue $vsExe
    } else {
        Write-Log "Visual Studio C++ Build Tools already installed: $vsPath"
    }

    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $DlDir

    Write-Log "Verifying installed tools..."
    $cmakeExe = @("C:\Program Files\CMake\bin\cmake.exe", "C:\Program Files (x86)\CMake\bin\cmake.exe") |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $cmakeExe) { throw "CMake not found after install." }
    Write-Log "Found CMake: $cmakeExe"

    if (-not (Test-Path "C:\Program Files\Git\cmd\git.exe")) { throw "Git not found after install." }
    Write-Log "Found Git: C:\Program Files\Git\cmd\git.exe"

    $isccExe = @("C:\Program Files (x86)\Inno Setup 6\ISCC.exe", "C:\Program Files\Inno Setup 6\ISCC.exe") |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $isccExe) { throw "Inno Setup ISCC.exe not found after install." }
    Write-Log "Found Inno Setup: $isccExe"

    $pyExe = @("C:\Python312\python.exe", "C:\Program Files\Python312\python.exe", "C:\Program Files\Python313\python.exe") |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $pyExe) { throw "Python 3 not found after install." }
    Write-Log "Found Python 3: $pyExe"

    if (-not (Test-Path $vswhere)) { throw "vswhere.exe not found; Visual Studio Build Tools did not install." }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) { throw "MSVC x86/x64 Build Tools component not found in Visual Studio installation." }
    Write-Log "Found Visual Studio C++ Build Tools: $vsPath"

    Set-Content -Path $StatusPath -Value "OK" -Encoding ASCII
    Write-Log "Setup complete! VM is ready for local NamStage Windows x64 builds."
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
