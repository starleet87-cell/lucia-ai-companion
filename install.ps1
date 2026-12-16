# Lucia AI companion installer for Windows (PowerShell 5.1 or newer).
#
#   irm https://raw.githubusercontent.com/starleet87-cell/lucia-ai-companion/main/install.ps1 | iex
#
# or, from a downloaded copy:  powershell -ExecutionPolicy Bypass -File install.ps1
#
# What it does (nothing else, no admin rights needed):
#   1. gets the newest Lucia release into %USERPROFILE%\lucia-ai-companion (or uses the copy you run it from)
#   2. makes a private Python environment there (.venv) and installs Lucia's Python packages into it
#   3. downloads the console files from the GitHub release (checksums verified) and the community map data
#   4. runs the setup wizard (your PS5's address, which AI, the voice). Keys stay in .env on this computer.
$ErrorActionPreference = "Stop"

$Repo = if ($env:LUCIA_REPO) { $env:LUCIA_REPO } else { "starleet87-cell/lucia-ai-companion" }
$Dir = if ($env:LUCIA_DIR) { $env:LUCIA_DIR } else { Join-Path $env:USERPROFILE "lucia-ai-companion" }

function Fail($msg) { Write-Host "`nERROR: $msg" -ForegroundColor Red; exit 1 }

Write-Host "Lucia AI companion installer`n"

# --- Python 3.10+ (the py launcher from python.org, or python on PATH; not the Microsoft Store stub)
$Py = $null
foreach ($cand in @(@("py", "-3"), @("python"))) {
    try {
        $exe = $cand[0]; $pre = @($cand | Select-Object -Skip 1)
        & $exe @pre -c "import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)" 2>$null
        if ($LASTEXITCODE -eq 0) { $Py = $cand; break }
    } catch { }
}
if (-not $Py) {
    Fail "Python 3.10 or newer is needed. Install it from https://www.python.org/downloads/ (tick 'Add python.exe to PATH'), then run this again."
}
$PyExe = $Py[0]; $PyPre = @($Py | Select-Object -Skip 1)
Write-Host ("Python: " + (& $PyExe @PyPre --version))

# --- the code
$Self = $null
if ($PSCommandPath -and (Test-Path (Join-Path (Split-Path $PSCommandPath) "bridge\lucia_cli.py"))) {
    $Self = Split-Path $PSCommandPath
}
if ($Self) {
    $Dir = $Self
    Write-Host "Using this copy: $Dir"
} elseif (Test-Path (Join-Path $Dir "bridge\lucia_cli.py")) {
    Write-Host "Lucia is already in $Dir (to update it later: $Dir\lucia.cmd update)"
} else {
    if ($Repo -like "*__*") { Fail "This installer doesn't know its GitHub repo. Set `$env:LUCIA_REPO = 'owner/name' and run it again." }
    try {
        $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ "User-Agent" = "lucia-ai-companion-installer" }
    } catch { Fail "Couldn't find the newest release of $Repo (no internet, or no release yet)." }
    $tag = $rel.tag_name
    Write-Host "Downloading Lucia $tag into $Dir"
    $zip = Join-Path $env:TEMP "lucia-$tag.zip"
    Invoke-WebRequest -Uri "https://github.com/$Repo/archive/refs/tags/$tag.zip" -OutFile $zip -UseBasicParsing
    $tmp = Join-Path $env:TEMP "lucia-$tag"
    if (Test-Path $tmp) { Remove-Item $tmp -Recurse -Force }
    Expand-Archive -Path $zip -DestinationPath $tmp
    $inner = Get-ChildItem $tmp | Select-Object -First 1
    New-Item -ItemType Directory -Force -Path $Dir | Out-Null
    Copy-Item -Path (Join-Path $inner.FullName "*") -Destination $Dir -Recurse -Force
    Remove-Item $zip, $tmp -Recurse -Force
}
Set-Location $Dir

# --- private Python environment
$VenvPy = Join-Path $Dir ".venv\Scripts\python.exe"
if (-not (Test-Path $VenvPy)) {
    Write-Host "Making the Python environment (.venv)"
    & $PyExe @PyPre -m venv .venv
    if ($LASTEXITCODE -ne 0) { Fail "Couldn't make a Python environment." }
}
Write-Host "Installing Python packages (aiohttp, Pillow, anthropic)"
& $VenvPy -m pip install --quiet --upgrade pip
& $VenvPy -m pip install --quiet -r bridge\requirements.txt
if ($LASTEXITCODE -ne 0) { Fail "Installing the Python packages failed (see above)." }

# --- downloads + setup wizard
& $VenvPy bridge\lucia_cli.py install

Write-Host ""
Write-Host "Done. To start Lucia:   $Dir\lucia.cmd start"
Write-Host "Then open http://localhost:8787 and press `"Load Lucia into the game`" once you're in gameplay."
