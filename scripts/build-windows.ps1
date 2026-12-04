param(
    [string]$ObsDirectory = "$env:ProgramFiles\obs-studio",
    [string]$DependencyRoot,
    [string]$Configuration = 'Release',
    [int]$Parallel = 4,
    [switch]$SkipMod
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (!$DependencyRoot) { $DependencyRoot = Join-Path $root 'tools/pinned' }
& python (Join-Path $PSScriptRoot 'fetch-dependencies.py') windows --destination $DependencyRoot
if ($LASTEXITCODE) { throw 'Dependency verification failed.' }
$buildRoot = Join-Path $root 'build-windows'
$output = Join-Path $root 'artifacts\windows'
New-Item -ItemType Directory -Force -Path $buildRoot, $output | Out-Null
. (Join-Path $PSScriptRoot 'windows-env.ps1')
$vs = Enter-MsvcEnvironment
$missing = @('cmake', 'ninja') | Where-Object { !(Get-Command "$_.exe" -ErrorAction SilentlyContinue) }
if ($missing) {
    throw "$($missing -join ' and ') not found on PATH after entering the Visual Studio environment, which does not provide them; install them with 'pip install cmake ninja' and add that directory to PATH."
}
$msvc = Get-ChildItem -LiteralPath "$vs\VC\Tools\MSVC" -Directory | Sort-Object Name -Descending | Select-Object -First 1
$nativeTools = Join-Path $msvc.FullName 'bin\Hostx64\x64'
$launcher = @()
if (Get-Command ccache -ErrorAction SilentlyContinue) {
    $launcher = @('-DCMAKE_C_COMPILER_LAUNCHER=ccache', '-DCMAKE_CXX_COMPILER_LAUNCHER=ccache')
}
$geodeVersion = (Get-Content -LiteralPath (Join-Path $root 'mod.json') -Raw | ConvertFrom-Json).geode.TrimStart('v')
# package-windows.ps1 bundles this loader folder, resources included, for players without Geode.
$loaderResources = Join-Path $DependencyRoot "geode-windows-$geodeVersion/geode/resources/geode.loader"
New-Item -ItemType Directory -Force -Path $loaderResources | Out-Null
Copy-Item -Path (Join-Path $DependencyRoot 'geode-resources/*') -Destination $loaderResources -Recurse -Force
if (!$SkipMod) {
    & python (Join-Path $PSScriptRoot 'build-mod.py') windows --dependencies $DependencyRoot
    if ($LASTEXITCODE) { throw 'Mod build failed. It runs in Docker, so start Docker Desktop first.' }
}
$obsDll = Join-Path $ObsDirectory 'bin\64bit\obs.dll'
if (!(Test-Path -LiteralPath $obsDll)) { throw "OBS DLL not found at $obsDll" }
$exports = & "$nativeTools\dumpbin.exe" /exports $obsDll
if ($LASTEXITCODE) { throw 'Could not read OBS DLL exports.' }
$names = @($exports | ForEach-Object { if ($_ -match '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]+\s+(\S+)') { $Matches[1] } })
if ($names.Count -lt 100) { throw 'Unexpected OBS DLL export list.' }
$def = Join-Path $buildRoot 'obs.def'
@('LIBRARY obs.dll', 'EXPORTS') + $names | Set-Content -LiteralPath $def -Encoding ascii
$obsLib = Join-Path $buildRoot 'obs.lib'
& "$nativeTools\lib.exe" /nologo /machine:x64 "/def:$def" "/out:$obsLib"
if ($LASTEXITCODE) { throw 'Could not generate the OBS import library.' }
Reset-CMakeBuildDirectory -BuildDirectory "$buildRoot\obs" -Generator 'Ninja' -RepositoryRoot $root
& cmake -S "$root\obs-plugin" -B "$buildRoot\obs" -G Ninja "-DCMAKE_BUILD_TYPE=$Configuration" "-DOBS_IMPORT_LIBRARY=$obsLib" "-DOBS_SDK=$DependencyRoot/obs-sdk" "-DSIMDE_INCLUDE=$DependencyRoot/simde" '-DOBS_JUKEBOX_QA=OFF' @launcher
if ($LASTEXITCODE) { throw 'OBS plugin configuration failed.' }
& cmake --build "$buildRoot\obs" --parallel $Parallel
if ($LASTEXITCODE) { throw 'OBS plugin compilation failed.' }
$builtPlugin = "$buildRoot\obs\separate-song.dll"
$stagedPlugin = "$output\separate-song.dll"
if (!(Test-Path -LiteralPath $stagedPlugin) -or
    (Get-FileHash -LiteralPath $builtPlugin).Hash -ne (Get-FileHash -LiteralPath $stagedPlugin).Hash) {
    Copy-Item -LiteralPath $builtPlugin -Destination $stagedPlugin -Force
}
Copy-Item -LiteralPath "$DependencyRoot\fleym.nongd.geode" -Destination "$output\fleym.nongd.geode" -Force
Get-ChildItem -LiteralPath $output -File | Get-FileHash -Algorithm SHA256 | Format-Table Path, Hash -AutoSize
