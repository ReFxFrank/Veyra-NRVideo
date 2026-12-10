<#
.SYNOPSIS
    Control a running Veyra through its local control API (presets, frame generation, SR, NR, compare, capture).

.DESCRIPTION
    Veyra writes control.json ({endpoint, token, pid, started}) to its data directory while
    "Settings -> Recording & Camera -> Allow local tools to control Veyra" is on, and deletes it when
    control is turned off or Veyra exits. This script reads that file on every run (the token changes
    each time control is enabled), calls the loopback endpoint with the bearer token and prints the
    result. It never prints the token and never sends an Origin header (Veyra refuses browser requests).

    It only trusts a control.json owned by the current Windows account (Veyra writes it owner-only),
    so a file another account planted in a shared folder is ignored. Keep this script in a folder only
    you can write to: Stream Deck runs it with your rights.

    Works with Windows PowerShell 5.1 and PowerShell 7.

.EXAMPLE
    veyra-ctl.ps1 preset next
    veyra-ctl.ps1 preset "Night gaming"
    veyra-ctl.ps1 preset -Name "1080"     (exactly this name, even digits or extra spaces)
    veyra-ctl.ps1 fg cycle
    veyra-ctl.ps1 fg 3
    veyra-ctl.ps1 compare toggle
    veyra-ctl.ps1 state

.NOTES
    Exit codes: 0 done or already so, 1 refused or invalid, 2 Veyra not reachable / control off, 3 usage error.
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)][string]$Command,
    [Parameter(Position = 1, ValueFromRemainingArguments = $true)][string[]]$Arguments,
    # Path of control.json. Default: $env:VEYRA_CONTROL_FILE, else the newest control.json owned by you
    # under %LOCALAPPDATA%\Programs\*\runtime_local\user-data-*\ or this script's portable root.
    [string]$ControlFile,
    # preset only: select by this exact saved or shown name (no trimming, no keyword parsing).
    [string]$Name,
    # preset only: select by this library index.
    [int]$Index = -1,
    # Print the raw JSON reply instead of a summary.
    [switch]$Json
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
# Windows PowerShell 5.1 otherwise sends "Expect: 100-continue" and holds a JSON body back ~350 ms.
[System.Net.ServicePointManager]::Expect100Continue = $false

$usage = @'
Usage: veyra-ctl.ps1 <command> [argument] [-ControlFile <path>] [-Json]

  state                       show playback, enhancement and capture state
  presets                     list presets of the current mode (index, name, label)
  preset next | prev          switch to the next / previous preset
  preset <index> | <name>     apply a preset by index (digits) or its name as saved or shown
  preset -Index <n>           apply by index (indexes shift when presets are added or removed)
  preset -Name <name>         apply by exactly this name, even one that is only digits
  fg on | off                 frame generation on / off
  fg cycle                    next frame generation multiplier
  fg <n>                      set the multiplier (must be offered by the current backend)
  sr on | off                 super resolution on / off
  nr on | off                 NR master switch, as the hotkey
  compare toggle              compare on (last mode) / off
  compare off | original | split | 0 | 1 | 2
  screenshot                  save a screenshot
  record start | stop         start / stop recording
  replay save                 save the instant replay buffer
'@

function Exit-With([int]$Code, [string]$Message) {
    if ($Message) { [Console]::Error.WriteLine($Message) }
    exit $Code
}

$me = [System.Security.Principal.WindowsIdentity]::GetCurrent().User

# Veyra writes control.json owned by the account it runs as; any other owner means
# another account put it there.
function Test-OwnedByMe([string]$Path) {
    try {
        $owner = (Get-Acl -LiteralPath $Path).GetOwner([System.Security.Principal.SecurityIdentifier])
        return $owner -eq $me
    } catch { return $false }
}

function Find-ControlFile {
    if ($ControlFile) { return $ControlFile }
    if ($env:VEYRA_CONTROL_FILE) { return $env:VEYRA_CONTROL_FILE }
    $patterns = @()
    if ($env:LOCALAPPDATA) { $patterns += (Join-Path $env:LOCALAPPDATA 'Programs\*\runtime_local\user-data-*\control.json') }
    $patterns += (Join-Path $PSScriptRoot '..\..\runtime_local\user-data-*\control.json')
    $found = foreach ($pattern in $patterns) { Get-ChildItem -Path $pattern -File -ErrorAction SilentlyContinue }
    $newest = $found | Where-Object { Test-OwnedByMe $_.FullName } | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    if ($newest) { return $newest.FullName }
    return $null
}

# Read without blocking Veyra: it replaces or deletes the file while we may hold it.
function Read-SharedText([string]$Path) {
    $share = [System.IO.FileShare]::ReadWrite -bor [System.IO.FileShare]::Delete
    $stream = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, $share)
    try {
        # The owner is checked on the handle the text is read from, so the file that is
        # trusted is the file that is parsed.
        $acl = if ($PSVersionTable.PSVersion.Major -ge 6) { [System.IO.FileSystemAclExtensions]::GetAccessControl($stream) } else { $stream.GetAccessControl() }
        if ($acl.GetOwner([System.Security.Principal.SecurityIdentifier]) -ne $me) { throw 'control file owned by another account' }
        if ($stream.Length -gt 4096) { throw 'control file too large' }
        $reader = New-Object System.IO.StreamReader($stream, [System.Text.Encoding]::UTF8)
        return $reader.ReadToEnd()
    } finally { $stream.Dispose() }
}

function Read-Connection {
    $path = Find-ControlFile
    if (-not $path -or -not (Test-Path -LiteralPath $path -PathType Leaf)) {
        Exit-With 2 'Veyra is not running, or local control is off. Turn on "Allow local tools to control Veyra" in Settings -> Recording & Camera (or pass -ControlFile).'
    }
    if (-not (Test-OwnedByMe $path)) {
        Exit-With 2 "The Veyra control file is not owned by your account; refusing to use it ($path)."
    }
    try { $connection = Read-SharedText $path | ConvertFrom-Json }
    catch { Exit-With 2 "Cannot read the Veyra control file ($path)." }
    foreach ($field in 'endpoint', 'token') {
        if (-not ($connection.PSObject.Properties.Name -contains $field) -or -not $connection.$field) {
            Exit-With 2 "The Veyra control file has no $field ($path)."
        }
    }
    # The token only ever goes to the loopback endpoint Veyra listens on.
    if ($connection.endpoint -notmatch '^http://127\.0\.0\.1:\d{1,5}/control/$') {
        Exit-With 2 "The Veyra control file names an unexpected endpoint; refusing to send the token there."
    }
    if (($connection.PSObject.Properties.Name -contains 'pid') -and $connection.pid) {
        $left = 'Veyra is not running (the control file is left over from an earlier run).'
        $id = 0L
        if (-not [int64]::TryParse([string]$connection.pid, [ref]$id) -or $id -le 0 -or $id -gt [int]::MaxValue) { Exit-With 2 $left }
        $process = Get-Process -Id ([int]$id) -ErrorAction SilentlyContinue
        if (-not $process) { Exit-With 2 $left }
        # A reused pid is another program: the start time must match too.
        if (($connection.PSObject.Properties.Name -contains 'started') -and $connection.started) {
            $started = $null
            # A start time we may not read is not trusted either: another account's process
            # (the pid was reused), or a Veyra running elevated, which is not supported.
            try { $started = [uint64]$process.StartTime.ToFileTimeUtc() } catch { $started = $null }
            if ($null -eq $started -or $started -ne [uint64]$connection.started) { Exit-With 2 $left }
        }
    }
    return $connection
}

function Invoke-Veyra([string]$Method, [string]$Route, $Body) {
    $connection = Read-Connection
    $request = @{
        Method          = $Method
        Uri             = $connection.endpoint + $Route
        Headers         = @{ Authorization = 'Bearer ' + $connection.token }
        TimeoutSec      = 5
        UseBasicParsing = $true
    }
    if ($Method -eq 'POST') {
        # Always a body: Veyra needs Content-Length on every POST, and an empty JSON
        # object is what routes without parameters accept. Bytes, so a preset name
        # outside Latin-1 survives Windows PowerShell 5.1.
        $text = if ($null -ne $Body) { $Body | ConvertTo-Json -Compress } else { '{}' }
        $request.Body = [System.Text.Encoding]::UTF8.GetBytes($text)
        $request.ContentType = 'application/json; charset=utf-8'
    }
    for ($attempt = 0; $attempt -lt 2; $attempt++) {
        try {
            return Invoke-RestMethod @request
        } catch {
            $status = $null
            $response = $_.Exception.PSObject.Properties['Response']
            if ($response -and $response.Value) { $status = [int]$response.Value.StatusCode }
            if ($null -eq $status) {
                Exit-With 2 'Veyra is not reachable. It may have closed, or local control was turned off.'
            }
            # Writes are limited to one every 300 ms, reads to one every 250 ms: wait once and retry.
            if ($status -eq 429 -and $attempt -eq 0) { Start-Sleep -Milliseconds 350; continue }
            $detail = $null
            if ($_.ErrorDetails -and $_.ErrorDetails.Message) {
                try { $detail = $_.ErrorDetails.Message | ConvertFrom-Json } catch { $detail = $null }
            }
            if ($status -eq 404 -and $detail -and $detail.error -eq 'not found') {
                Exit-With 2 'Local control is off in Veyra, or this Veyra version does not support that command.'
            }
            if ($status -eq 403) {
                Exit-With 2 'Veyra refused the credentials (control was turned off and on again?). Re-run the command.'
            }
            $text = if ($detail) {
                if (($detail.PSObject.Properties.Name -contains 'message') -and $detail.message) { $detail.message } else { $detail.error }
            } else { "HTTP $status" }
            if ($Json -and $_.ErrorDetails) { Write-Output $_.ErrorDetails.Message }
            Exit-With 1 "Refused ($status): $text"
        }
    }
}

function Write-Result($Reply) {
    if ($Json) { $Reply | ConvertTo-Json -Compress -Depth 5; return }
    $message = if (($Reply.PSObject.Properties.Name -contains 'message') -and $Reply.message) { ': ' + $Reply.message } else { '' }
    Write-Output ("{0}{1}" -f $Reply.result, $message)
}

function Get-Switch([string]$Value) {
    switch -Regex ($Value) {
        '^(on|true|1|enable|enabled)$' { return $true }
        '^(off|false|0|disable|disabled)$' { return $false }
        default { Exit-With 3 "Expected on or off, got '$Value'.`n$usage" }
    }
}

$argument = if ($Arguments) { ($Arguments -join ' ').Trim() } else { '' }
switch ($Command) {
    'state' {
        $reply = Invoke-Veyra GET 'state' $null
        if ($Json) { $reply | ConvertTo-Json -Compress -Depth 5 } else { $reply | Format-List | Out-String -Width 160 | Write-Output }
    }
    'presets' {
        $reply = Invoke-Veyra GET 'presets' $null
        if ($Json) { $reply | ConvertTo-Json -Compress -Depth 5; break }
        Write-Output ("Mode: {0}   Current: {1}" -f $reply.mode, $(if ($reply.current) { $reply.current } else { '(custom)' }))
        $reply.items | ForEach-Object {
            $shown = if ($_.label -and $_.label -ne $_.name) { "  ($($_.label))" } else { '' }
            Write-Output ("{0}{1,4}  {2}{3}" -f $(if ($_.name -eq $reply.current) { '*' } else { ' ' }), $_.index, $_.name, $shown)
        }
    }
    'preset' {
        if ($PSBoundParameters.ContainsKey('Name')) {
            if ($argument) { Exit-With 3 $usage }
            Write-Result (Invoke-Veyra POST 'preset' @{ name = $Name })
        }
        elseif ($Index -ge 0) {
            if ($argument) { Exit-With 3 $usage }
            Write-Result (Invoke-Veyra POST 'preset' @{ index = $Index })
        }
        elseif (-not $argument) { Exit-With 3 $usage }
        elseif ($argument -eq 'next' -or $argument -eq 'prev') { Write-Result (Invoke-Veyra POST "preset/$($argument.ToLowerInvariant())" $null) }
        elseif ($argument -match '^\d{1,6}$') { Write-Result (Invoke-Veyra POST 'preset' @{ index = [int]$argument }) }
        else { Write-Result (Invoke-Veyra POST 'preset' @{ name = $argument }) }
    }
    'fg' {
        if ($argument -match '^(cycle|next)$') { Write-Result (Invoke-Veyra POST 'fg/multiplier/next' $null) }
        elseif ($argument -match '^(\d{1,2})x?$') { Write-Result (Invoke-Veyra POST 'fg/multiplier' @{ value = [int]$Matches[1] }) }
        else { Write-Result (Invoke-Veyra POST 'fg' @{ enabled = (Get-Switch $argument) }) }
    }
    'sr' { Write-Result (Invoke-Veyra POST 'sr' @{ enabled = (Get-Switch $argument) }) }
    'nr' { Write-Result (Invoke-Veyra POST 'nr' @{ enabled = (Get-Switch $argument) }) }
    'compare' {
        $modes = @{ 'off' = 0; 'original' = 1; 'split' = 2; '0' = 0; '1' = 1; '2' = 2 }
        if ($argument -eq 'toggle') { Write-Result (Invoke-Veyra POST 'compare/toggle' $null) }
        elseif ($modes.ContainsKey($argument)) { Write-Result (Invoke-Veyra POST 'compare' @{ mode = $modes[$argument] }) }
        else { Exit-With 3 $usage }
    }
    'screenshot' {
        if ($argument) { Exit-With 3 $usage }
        Write-Result (Invoke-Veyra POST 'screenshot' $null)
    }
    'record' {
        if ($argument -ne 'start' -and $argument -ne 'stop') { Exit-With 3 $usage }
        Write-Result (Invoke-Veyra POST "record/$($argument.ToLowerInvariant())" $null)
    }
    'replay' {
        if ($argument -ne 'save') { Exit-With 3 $usage }
        Write-Result (Invoke-Veyra POST 'replay/save' $null)
    }
    default { Exit-With 3 $usage }
}
exit 0
