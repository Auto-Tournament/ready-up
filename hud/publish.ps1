# Builds the Auto Tournament HUD addon and publishes it to its Workshop item from the command line.
#
#   powershell -ExecutionPolicy Bypass -File hud\publish.ps1 -Note "what changed"
#   ... -Cli C:\x\steam-workshop-cli.exe   when the tool is not in %LOCALAPPDATA%\steam-workshop-cli
#   ... -DryRun       build and pack, print the plan, upload nothing
#   ... -NoBuild      publish what hud\build.ps1 compiled last time
#
# Steps: hud\build.ps1, hud\tools\packvpk.py (the VPK Workshop Tools would upload, named after the
# item), then steam-workshop-cli (https://github.com/ewolf-studio/steam-workshop-cli; build it with
# `dotnet build src/SteamWorkshopCli/SteamWorkshopCli.csproj -c Release` after a recursive clone).
# The Steam client must be running, logged in as the item's owner. Title, description and preview
# stay as they are; visibility stays public (the tool would otherwise make the item private) and
# the tags stay cs2 + map. See hud\README.md.

param(
    [string]$Cli = $env:STEAM_WORKSHOP_CLI,
    [Parameter(Mandatory = $true)][string]$Note,
    [string]$Item = "3827905393",
    [string]$Cs2 = "",
    [string]$Addon = "at_hud",
    [switch]$DryRun,
    [switch]$NoBuild
)

$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path

if (-not $Cli) { $Cli = Join-Path $env:LOCALAPPDATA "steam-workshop-cli\steam-workshop-cli.exe" }
if (-not (Test-Path $Cli)) {
    throw "steam-workshop-cli not found at $Cli. Build it (hud\README.md), copy bin\Release\net8.0 to %LOCALAPPDATA%\steam-workshop-cli, or pass -Cli."
}

if (-not $NoBuild) {
    $buildArgs = @("-ExecutionPolicy", "Bypass", "-File", (Join-Path $here "build.ps1"), "-Addon", $Addon)
    if ($Cs2) { $buildArgs += @("-Cs2", $Cs2) }
    & powershell @buildArgs
    if ($LASTEXITCODE) { throw "hud\build.ps1 failed." }
}

if (-not $Cs2) {
    $steam = (Get-ItemProperty "HKCU:\Software\Valve\Steam" -ErrorAction SilentlyContinue).SteamPath
    if (-not $steam) { $steam = "C:\Program Files (x86)\Steam" }
    $libs = @($steam)
    $vdf = Join-Path $steam "steamapps\libraryfolders.vdf"
    if (Test-Path $vdf) {
        foreach ($m in (Select-String -Path $vdf -Pattern '"path"\s+"(.+?)"' -AllMatches).Matches) {
            $libs += $m.Groups[1].Value.Replace('\\', '\')
        }
    }
    foreach ($lib in $libs) {
        $dir = Join-Path $lib "steamapps\common\Counter-Strike Global Offensive"
        if (Test-Path (Join-Path $dir "game\bin\win64\cs2.exe")) { $Cs2 = $dir; break }
    }
    if (-not $Cs2) { throw "Counter-Strike 2 not found. Pass -Cs2 <install folder>." }
}
$game = Join-Path $Cs2 "game\csgo_addons\$Addon"
if (-not (Test-Path (Join-Path $game "panorama"))) { throw "No compiled addon in $game. Run hud\build.ps1." }

$work = Join-Path ([System.IO.Path]::GetTempPath()) "at_hud_publish"
if (Test-Path $work) { Remove-Item $work -Recurse -Force }
$content = Join-Path $work "content"
New-Item -ItemType Directory -Force -Path $content | Out-Null

& python -I (Join-Path $here "tools\packvpk.py") $game $content $Item
if ($LASTEXITCODE) { throw "hud\tools\packvpk.py failed." }

# Workshop Tools uploads this next to the VPK, and the game needs it: it names the addon
# (source_folder) the item mounts as. Without it clients had the files but no HUD (2026-12-03).
# Same bytes as Workshop Tools writes: KeyValues, tabs, LF, no BOM.
$now = [DateTimeOffset]::UtcNow
$publishData = "`"publish_data`"`n{`n`t`"title`"`t`"`"`n`t`"source_folder`"`t`"$Addon`"`n" +
               "`t`"publish_time`"`t`"$($now.ToUnixTimeSeconds())`"`n" +
               "`t`"publish_time_readable`"`t`"$($now.LocalDateTime.ToString('MM/dd/yyyy hh:mm:ss tt', [Globalization.CultureInfo]::InvariantCulture))`"`n}`n"
[IO.File]::WriteAllText((Join-Path $content "publish_data.txt"), $publishData, (New-Object Text.UTF8Encoding $false))

$noteFile = Join-Path $work "changelog.txt"
Set-Content -Path $noteFile -Value $Note -Encoding utf8 -NoNewline
$manifest = [ordered]@{
    appId           = 730
    publishedFileId = [uint64]$Item
    contentFolder   = $content
    visibility      = "public"
    tags            = @("cs2", "map")
    defaultLanguage = "english"
    languages       = @(@{ lang = "english"; changelogFile = $noteFile })
}
$manifestFile = Join-Path $work "manifest.json"
$manifest | ConvertTo-Json -Depth 4 | Set-Content -Path $manifestFile -Encoding utf8

# The tool writes steam_appid.txt into the current folder: run it from the work folder.
Push-Location $work
try {
    if ($DryRun) {
        & $Cli publish --manifest $manifestFile --dry-run
        & $Cli info --app 730 --item $Item
    } else {
        & $Cli publish --manifest $manifestFile
        if ($LASTEXITCODE) { throw "steam-workshop-cli publish failed (exit $LASTEXITCODE)." }
        & $Cli info --app 730 --item $Item
        Write-Output "Published. Your client has it now; servers get it once Steam has processed it (hud\README.md)."
    }
} finally {
    Pop-Location
}
