$ErrorActionPreference = 'Stop'
$sessionCode = Invoke-RestMethod -Uri 'http://127.0.0.1:4179/pair' -TimeoutSec 3
if ($sessionCode -cnotmatch '^[0-9a-f]{48}$') {
    throw 'The local Wokwi relay is not ready.'
}
Set-Clipboard -Value "LINK $sessionCode"
Write-Host 'Paste the copied command into the Wokwi Serial Monitor and press Enter.'
