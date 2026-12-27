# Configures and builds kyty_emulator in a separate build directory with extra compiler/linker flags
# (for A/B-ing build options against _Build\windows). Output: <dir>\kyty_emulator.exe.
#   -Name v3 -Flags '/clang:-march=x86-64-v3 /clang:-ffp-contract=off'
#   -Lto thin|full adds link-time optimization; -LinkFlags adds linker flags; -Jobs limits ninja.
param([string]$Name, [string]$Flags = '', [string]$Lto = '', [string]$LinkFlags = '', [int]$Jobs = 0)
$src = 'C:\Dev\KytyPS5'
$dir = "$src\_Build\windows_$Name"
$log = "C:\Dev\kyty_tools\build_$Name.log"
$vs  = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$bat = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$release = "/O2 /Ob2 /DNDEBUG $Flags"
if ($Lto -ne '') { $release += " -flto=$Lto" }
$link = "/INCREMENTAL:NO $LinkFlags"
$configure = "cmake -S $src -B $dir -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl " +
    "-DCMAKE_PREFIX_PATH=C:/Qt/6.10.3/msvc2022_64 -DKYTY_GLSLANG_VALIDATOR=C:/Dev/glslang-16.7.0-windows-x86_64-release/bin/glslang.exe " +
    "`"-DCMAKE_C_FLAGS_RELEASE=$release`" `"-DCMAKE_CXX_FLAGS_RELEASE=$release`" `"-DCMAKE_EXE_LINKER_FLAGS_RELEASE=$link`""
$parallel = if ($Jobs -gt 0) { "-- -j $Jobs" } else { '' }
$build = "cmake --build $dir --target kyty_emulator $parallel"
$start = Get-Date
cmd /c "`"$bat`" >nul 2>nul && $configure && $build" > $log 2>&1
"exit $LASTEXITCODE after {0:N0} s" -f ((Get-Date) - $start).TotalSeconds
$exe = Get-Item "$dir\kyty_emulator.exe" -ErrorAction SilentlyContinue
if ($exe) { "{0} {1:N0} bytes {2}" -f $exe.FullName, $exe.Length, $exe.LastWriteTime.ToString('HH:mm') }
