# Start a Codemagic build of this repository and download its IPA.
#
#   powershell -ExecutionPolicy Bypass -File tools\codemagic\build.ps1
#   ... -Workflow madeira-probe     (one minute: machine, Xcode, disk)
#   ... -Branch some-branch -OutDir C:\somewhere
#
# The Codemagic API token comes from the user variable CODEMAGIC_API_TOKEN
# (Codemagic: Account settings > API token). It is never printed.
# See docs/building-elsewhere.md.
param(
  [string]$Workflow = 'madeira-app',
  [string]$Branch = 'claude/lucid-mendel-hkfz1w',
  [string]$App = 'Madeira-offline-sync',
  [string]$OutDir = (Join-Path ([Environment]::GetFolderPath('UserProfile')) 'Downloads\Madeira-Codemagic'),
  [int]$PollSeconds = 30
)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$token = $env:CODEMAGIC_API_TOKEN
if (-not $token) { $token = [Environment]::GetEnvironmentVariable('CODEMAGIC_API_TOKEN', 'User') }
if (-not $token) { throw 'CODEMAGIC_API_TOKEN is not set (Codemagic: Account settings > API token).' }
$headers = @{ 'x-auth-token' = $token; 'Content-Type' = 'application/json' }

function Invoke-Codemagic([string]$Method, [string]$Uri, $Body) {
  $arguments = @{ Method = $Method; Uri = $Uri; Headers = $headers; UseBasicParsing = $true }
  if ($null -ne $Body) { $arguments.Body = ($Body | ConvertTo-Json -Depth 5) }
  Invoke-RestMethod @arguments
}

$apps = @((Invoke-Codemagic GET 'https://api.codemagic.io/apps').applications | Where-Object { $_.appName -eq $App })
if ($apps.Count -ne 1) { throw "Codemagic has $($apps.Count) applications named $App." }
$appId = $apps[0]._id

$started = Invoke-Codemagic POST 'https://api.codemagic.io/builds' @{ appId = $appId; workflowId = $Workflow; branch = $Branch }
$buildId = $started.buildId
Write-Host "Codemagic build started: https://codemagic.io/app/$appId/build/$buildId ($Workflow, $Branch)"

$last = ''
do {
  Start-Sleep -Seconds $PollSeconds
  $build = (Invoke-Codemagic GET "https://api.codemagic.io/builds/$buildId").build
  if ($build.status -ne $last) {
    Write-Host ('{0:HH:mm:ss}  {1}' -f (Get-Date), $build.status)
    $last = $build.status
  }
} while ($build.status -notin @('finished', 'failed', 'canceled', 'timeout', 'skipped'))

if ($build.startedAt -and $build.finishedAt) {
  $minutes = [math]::Ceiling(([datetime]$build.finishedAt - [datetime]$build.startedAt).TotalMinutes)
  Write-Host "Build time: about $minutes minute(s)"
}
if ($build.status -ne 'finished') {
  if ($build.message) { Write-Host $build.message }
  throw "Codemagic build $($build.status): https://codemagic.io/app/$appId/build/$buildId"
}

$artefacts = @($build.artefacts)
if ($artefacts.Count -eq 0) { Write-Host 'The build kept no files.'; exit 0 }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
foreach ($artefact in $artefacts) {
  # The artefact URL needs the token; a time-limited public link does not.
  $expires = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds() + 600
  $public = Invoke-Codemagic POST "$($artefact.url)/public-url" @{ expiresAt = $expires }
  $target = Join-Path $OutDir $artefact.name
  Invoke-WebRequest -Uri $public.url -OutFile $target -UseBasicParsing
  Write-Host "Downloaded: $target"
}
