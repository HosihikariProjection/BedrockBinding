param(
    [string]$Configuration = "win-x64-server",
    [string]$Surface = "bedrock",
    [string]$ShimSource = "",
    [string]$Output = "artifacts/native/Hosihikari.Binding.Bedrock.Shim.dll",
    [string]$LeviLaminaRoot = "",
    [string]$BedrockRuntimeData = "",
    [string]$PrelinkExe = "",
    [string[]]$AdditionalIncludePath = @(),
    [switch]$SkipCommandDirector,
    [switch]$TestHookBridge
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
if ([string]::IsNullOrWhiteSpace($LeviLaminaRoot)) {
    $LeviLaminaRoot = Join-Path $RepoRoot "..\Third\LeviLamina-v0.13.5"
}
$LeviLaminaRoot = (Resolve-Path $LeviLaminaRoot).Path
$Output = if ([System.IO.Path]::IsPathRooted($Output)) { $Output } else { Join-Path $RepoRoot $Output }
$ShimDirectory = Join-Path $PSScriptRoot "generated\$Configuration\$Surface"
if ([string]::IsNullOrWhiteSpace($ShimSource)) {
    $ShimSource = Join-Path $ShimDirectory "binding_table.cpp"
}
$ShimSource = (Resolve-Path $ShimSource).Path
if (-not (Test-Path (Join-Path $ShimDirectory "hosihikari_abi.h"))) {
    throw "Generated BindingShim sources are missing under $ShimDirectory."
}

$OutputDirectory = Split-Path $Output -Parent
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null

$VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$VsRoot = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $VsRoot) { throw "Visual Studio with the C++ toolchain was not found." }
$DevCmd = Join-Path $VsRoot "Common7\Tools\VsDevCmd.bat"

# clang-cl, not cl: the carrier headers the director includes are not all accepted by MSVC.
$ClangCl = if ($env:HOSIHIKARI_CLANG_CL) {
    $env:HOSIHIKARI_CLANG_CL
} else {
    Join-Path "C:\Program Files\LLVM" "bin\clang-cl.exe"
}
if (-not (Test-Path $ClangCl)) { throw "clang-cl was not found at $ClangCl." }

$CommonFlags = "/nologo /std:c++20 /EHsc /MD /O2 /utf-8 /bigobj /DLL_PLAT_S /DLL_EXPORT /D_HAS_CXX23=1 /D_AMD64_ /DUNICODE /DWIN32_LEAN_AND_MEAN /DNDEBUG"

# The generated table is header-free; the command director includes carrier headers because
# the registry has no usable public path. Every game call is an import resolved at link time
# by prelink against the runtime data, so the shim still links no import library.
$Includes = @()
foreach ($candidate in @("src\common\common", "src")) {
    $path = Join-Path $LeviLaminaRoot $candidate
    if (Test-Path $path) { $Includes += @("/I$path", "/I$(Join-Path $path 'mc')") }
}
# entt is pinned as a source checkout locally, but CI only has the xmake package of it.
$EnttRoot = "$env:LOCALAPPDATA\Temp\entt-41aab92\src"
if (-not (Test-Path $EnttRoot)) {
    $EnttRoot = Get-ChildItem "$env:LOCALAPPDATA\Temp" -Directory -Filter "entt-*" -ErrorAction SilentlyContinue |
        ForEach-Object { Join-Path $_.FullName "src" } |
        Where-Object { Test-Path $_ } |
        Select-Object -First 1
}
if (-not $EnttRoot) {
    $EnttRoot = Get-ChildItem "$env:LOCALAPPDATA\Temp" -Directory -Filter "hosihikari-*" -ErrorAction SilentlyContinue |
        ForEach-Object { Join-Path $_.FullName "entt\*\src" } |
        ForEach-Object { Get-Item $_ -ErrorAction SilentlyContinue } |
        Select-Object -First 1 -ExpandProperty FullName
}
if ($EnttRoot) {
    $Includes += "/I$EnttRoot"
}
foreach ($package in Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages" -Recurse -Directory -Filter "include" -ErrorAction SilentlyContinue |
    Where-Object { -not ($EnttRoot -and (Test-Path $EnttRoot)) -or $_.FullName -notmatch '\\e\\entt\\' }) {
    $Includes += "/I$($package.FullName)"
}
foreach ($additional in $AdditionalIncludePath) {
    $Includes += "/I$((Resolve-Path $additional).Path)"
}
if (-not $SkipCommandDirector -and -not (Test-Path (Join-Path $LeviLaminaRoot "src"))) {
    throw "$LeviLaminaRoot carries no carrier headers; pass -SkipCommandDirector to build the table alone."
}
$IncludeArgs = ($Includes | ForEach-Object { "`"$_`"" }) -join " "

$TableObject = [System.IO.Path]::ChangeExtension($Output, ".table.obj")
$CommandObject = [System.IO.Path]::ChangeExtension($Output, ".command.obj")
$EventObject = [System.IO.Path]::ChangeExtension($Output, ".event_bridge.obj")
$Compile = "`"$ClangCl`" $CommonFlags /c `"$ShimSource`" /I `"$ShimDirectory`" /Fo:`"$TableObject`""
& cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $Compile"
if ($LASTEXITCODE -ne 0) { throw "clang-cl could not compile the shim." }

$Objects = @($TableObject)
$InlineObject = [System.IO.Path]::ChangeExtension($Output, ".inline_hook.obj")
$Compile = "`"$ClangCl`" $CommonFlags /c `"$(Join-Path $PSScriptRoot 'inline_hook.cpp')`" /I `"$ShimDirectory`" /Fo:`"$InlineObject`""
& cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $Compile"
if ($LASTEXITCODE -ne 0) { throw "clang-cl could not compile the inline hook machinery." }
$Objects += $InlineObject
$HookObject = [System.IO.Path]::ChangeExtension($Output, ".hook_bridge.obj")
$Compile = "`"$ClangCl`" $CommonFlags /c `"$(Join-Path $PSScriptRoot 'hook_bridge.cpp')`" /I `"$ShimDirectory`" /Fo:`"$HookObject`""
& cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $Compile"
if ($LASTEXITCODE -ne 0) { throw "clang-cl could not compile the hook bridge." }
$Objects += $HookObject
if (-not $SkipCommandDirector) {
    $DirectorSource = Join-Path $PSScriptRoot "command_director.cpp"
    $Compile = "`"$ClangCl`" $CommonFlags /c `"$DirectorSource`" /I `"$ShimDirectory`" $IncludeArgs /Fo:`"$CommandObject`""
    & cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $Compile"
    if ($LASTEXITCODE -ne 0) { throw "clang-cl could not compile the command director." }
    $Objects += $CommandObject
    $EventObject = [System.IO.Path]::ChangeExtension($Output, ".event_bridge.obj")
    $Compile = "`"$ClangCl`" $CommonFlags /c `"$(Join-Path $PSScriptRoot 'event_bridge.cpp')`" /I `"$ShimDirectory`" $IncludeArgs /Fo:`"$EventObject`""
    & cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $Compile"
    if ($LASTEXITCODE -ne 0) { throw "clang-cl could not compile the event bridge." }
    $Objects += $EventObject
    $ContainerObject = [System.IO.Path]::ChangeExtension($Output, ".container_bridge.obj")
    $Compile = "`"$ClangCl`" $CommonFlags /c `"$(Join-Path $PSScriptRoot 'container_bridge.cpp')`" /I `"$ShimDirectory`" $IncludeArgs /Fo:`"$ContainerObject`""
    & cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $Compile"
    if ($LASTEXITCODE -ne 0) { throw "clang-cl could not compile the container bridge." }
    $Objects += $ContainerObject
}

if ([string]::IsNullOrWhiteSpace($BedrockRuntimeData)) {
    $DataCandidates = Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\b\bedrockdata" -Recurse -Filter bedrock_runtime_data -ErrorAction SilentlyContinue
    if (-not $DataCandidates) {
        throw "bedrockdata is not installed; pass -BedrockRuntimeData."
    }
    $BedrockRuntimeData = $DataCandidates | Select-Object -First 1 -ExpandProperty FullName
} else {
    $BedrockRuntimeData = (Resolve-Path $BedrockRuntimeData).Path
}
if ([string]::IsNullOrWhiteSpace($PrelinkExe)) {
    $Prelink = Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\p\prelink" -Recurse -Filter prelink.exe -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending |
        Select-Object -First 1
    if (-not $Prelink) { throw "prelink.exe was not found; pass -PrelinkExe." }
    $PrelinkExe = $Prelink.FullName
}

$PrelinkDirectory = Join-Path $OutputDirectory "prelink"
if (Test-Path $PrelinkDirectory) { Remove-Item $PrelinkDirectory -Recurse -Force }
New-Item -ItemType Directory -Force -Path (Join-Path $PrelinkDirectory "lib") | Out-Null
& $PrelinkExe "server-windows-x64" $PrelinkDirectory $BedrockRuntimeData @Objects
if ($LASTEXITCODE -ne 0) { throw "prelink exited with $LASTEXITCODE." }

$BedrockRuntimeLibrary = Join-Path $PrelinkDirectory "lib\bedrock_runtime_api.lib"

# The carrier pins the fmt version; match that pin, then fall back to whichever install
# exists (a local tree can be ahead of the pin).
$FmtLibraries = @()
$CarrierLua = Join-Path $LeviLaminaRoot "xmake.lua"
if (Test-Path $CarrierLua) {
    $FmtPinMatch = Select-String -Path $CarrierLua -Pattern 'add_requires\("fmt\s+([0-9][^\s"]*)"\)' | Select-Object -First 1
    if ($FmtPinMatch) {
        $FmtBaseVersion = ($FmtPinMatch.Matches[0].Groups[1].Value -split '\+')[0]
        $FmtPinnedPattern = [regex]::Escape($FmtBaseVersion) + '(?:[+]|' + [regex]::Escape([string][IO.Path]::DirectorySeparatorChar) + ')'
        $FmtLibraries = @(Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\f\fmt" -Recurse -Filter fmt.lib -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match $FmtPinnedPattern })
    }
}
if ($FmtLibraries.Count -eq 0) {
    $FmtLibraries = @(Get-ChildItem "$env:LOCALAPPDATA\.xmake\packages\f\fmt" -Recurse -Filter fmt.lib -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending)
}
if ($FmtLibraries.Count -eq 0) { throw "fmt.lib is not installed." }

$LinkLog = Join-Path $OutputDirectory "shim-link.log"
$ObjectList = ($Objects | ForEach-Object { "`"$_`"" }) -join " "
function Invoke-ShimLink([string]$DirectLibrary) {
    $DirectArgument = if ($DirectLibrary) { "`"$DirectLibrary`"" } else { "" }
    $Command = "`"$ClangCl`" /nologo /LD $ObjectList `"$BedrockRuntimeLibrary`" $DirectArgument `"$($FmtLibraries[0].FullName)`" /Fe:`"$Output`" /link /DEMANGLE:NO /DELAYLOAD:bedrock_runtime.dll delayimp.lib > `"$LinkLog`" 2>&1"
    & cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $Command"
    return $LASTEXITCODE
}

$DirectLibrary = Join-Path $PrelinkDirectory (Join-Path "lib" "bedrock_runtime_direct.lib")
$DefFile = [System.IO.Path]::ChangeExtension($DirectLibrary, ".def")
$MsvcRoot = Join-Path $VsRoot (Join-Path "VC" (Join-Path "Tools" "MSVC"))
$MsvcVersion = Get-ChildItem $MsvcRoot | Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
$LibExe = Join-Path $MsvcRoot (Join-Path $MsvcVersion (Join-Path "bin" (Join-Path "Hostx64" (Join-Path "x64" "lib.exe"))))

# A round that yields no new name means the objects are as far as import libraries can take
# them. Every retried name is one the prelink data does not carry but the runtime exports.
$Imported = @()
for ($Attempt = 1; $Attempt -le 8; $Attempt++) {
    if ((Invoke-ShimLink $(if ($Imported.Count) { $DirectLibrary } else { $null })) -eq 0) { break }
    $Unresolved = @(Get-Content $LinkLog |
        Where-Object { $_ -match 'undefined symbol:' } |
        ForEach-Object { [regex]::Match($_, 'undefined symbol: (?:__imp_)?(\S+)') } |
        Where-Object { $_.Success } |
        ForEach-Object { $_.Groups[1].Value } |
        Where-Object { $_ -match '^\?' -and $Imported -notcontains $_ } |
        Sort-Object -Unique)
    if ($Unresolved.Count -eq 0 -or $Attempt -eq 8) {
        Get-Content $LinkLog -Tail 20
        throw "clang-cl could not link the shim."
    }

    $Imported += $Unresolved
    $Lines = @("LIBRARY bedrock_runtime.dll", "EXPORTS") + ($Imported | ForEach-Object { "  $_" })
    [System.IO.File]::WriteAllLines($DefFile, $Lines)
    & cmd.exe /c "`"$LibExe`" /nologo `/def:`"$DefFile`" `/out:`"$DirectLibrary`" /machine:x64 > nul 2>&1"
    if ($LASTEXITCODE -ne 0) { throw "lib.exe could not build the direct import library." }
    Write-Output "Link retry $Attempt with $($Imported.Count) direct import(s)."
}

Remove-Item $LinkLog -Force -ErrorAction SilentlyContinue
Remove-Item $TableObject, $CommandObject, $EventObject, $ContainerObject -Force -ErrorAction SilentlyContinue

if ($TestHookBridge) {
    $TestObject = [System.IO.Path]::ChangeExtension($Output, ".hook_tests.obj")
    $TestSource = Join-Path $PSScriptRoot "hook_tests.cpp"
    $Compile = "`"$ClangCl`" $CommonFlags /c `"$TestSource`" /I `"$ShimDirectory`" /Fo:`"$TestObject`""
    & cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $Compile"
    if ($LASTEXITCODE -ne 0) { throw "clang-cl could not compile the hook tests." }
    $TestExe = Join-Path $OutputDirectory "hook_tests.exe"
    $TestLink = "`"$ClangCl`" /nologo /EHsc /MD /Fe:`"$TestExe`" `"$TestObject`" `"$InlineObject`" `"$HookObject`""
    & cmd.exe /c "`"$DevCmd`" -arch=x64 -host_arch=x64 -no_logo >nul 2>&1 && $TestLink"
    if ($LASTEXITCODE -ne 0) { throw "clang-cl could not link the hook tests." }
    & $TestExe
    if ($LASTEXITCODE -ne 0) { throw "the hook tests failed." }
    Remove-Item $TestObject -Force -ErrorAction SilentlyContinue
}

Write-Output "Built $Output"
