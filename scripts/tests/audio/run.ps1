param([switch]$BuildOnly, [switch]$Bench, [Parameter(ValueFromRemainingArguments)][string[]]$Arguments)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot/../../..").Path
$program = if ($Bench) { 'bench' } else { 'playback-tests' }
Push-Location $repo
try {
    & python scripts/tests/audio/fixtures.py
    if ($LASTEXITCODE) { throw 'MP3 fixture generation failed.' }
    . ./scripts/windows-env.ps1
    Enter-MsvcEnvironment | Out-Null
    & cl.exe /nologo /c /DOBS_JUKEBOX_QA /std:c++20 /O2 /MD /DNDEBUG /EHsc /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /arch:AVX /Iscripts/tests/audio/stubs obs-plugin/PitchSimdAvx.cpp /Foartifacts/audio-tests/PitchSimdAvx.obj
    if ($LASTEXITCODE) { throw 'Audio test compilation failed.' }
    & cl.exe /nologo /c /DOBS_JUKEBOX_QA /std:c++20 /O2 /MD /DNDEBUG /EHsc /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /arch:AVX2 /Iscripts/tests/audio/stubs obs-plugin/PitchSimdAvx2.cpp /Foartifacts/audio-tests/PitchSimdAvx2.obj
    if ($LASTEXITCODE) { throw 'Audio test compilation failed.' }
    & cl.exe /nologo /DOBS_JUKEBOX_QA /std:c++20 /O2 /MD /DNDEBUG /EHsc /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /Iscripts/tests/audio/stubs "scripts/tests/audio/$program.cpp" obs-plugin/Decoder.cpp obs-plugin/PitchSimd.cpp scripts/tests/audio/stubs/UpdateNotice.cpp artifacts/audio-tests/PitchSimdAvx.obj artifacts/audio-tests/PitchSimdAvx2.obj /Foartifacts/audio-tests/ "/Feartifacts/audio-tests/$program.exe" /link ws2_32.lib advapi32.lib mfplat.lib mfreadwrite.lib mfuuid.lib ole32.lib winmm.lib avrt.lib
    if ($LASTEXITCODE) { throw 'Audio test compilation failed.' }
    if (!$BuildOnly) {
        & "./artifacts/audio-tests/$program.exe" @Arguments
        if ($LASTEXITCODE) { throw 'Audio regression tests failed.' }
    }
} finally { Pop-Location }
