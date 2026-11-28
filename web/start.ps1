# Starts the MX Player on ESP32 web converter on 127.0.0.1.
# A server is required: Web Serial needs a secure context, and the converter
# engine needs a cross-origin isolated page (COOP/COEP).

$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot

$python = $null
foreach ($candidate in @('python', 'py')) {
    if (Get-Command $candidate -ErrorAction SilentlyContinue) { $python = $candidate; break }
}

if (-not $python) {
    Write-Host 'Python 3 is required. Install it from python.org and run this again.'
    Read-Host 'Press Enter to close'
    exit 1
}

if ($python -eq 'py') { & py -3 serve.py } else { & python serve.py }
