# Lists a DLL's exports sorted by address (dumpbin), around the export named $Near.
param([string]$Dll = 'C:\Windows\System32\VCRUNTIME140.dll', [string]$Near = '_NLG_Return2')
$vs  = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$bat = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$out = cmd /c "`"$bat`" >nul 2>nul && dumpbin /nologo /exports `"$Dll`""
$rows = foreach ($l in $out) { if ($l -match '^\s+\d+\s+[0-9A-Fa-f]+\s+([0-9A-Fa-f]{8})\s+(\S+)') { [pscustomobject]@{ Rva = [Convert]::ToInt64($Matches[1], 16); Name = $Matches[2] } } }
$rows = @($rows | Sort-Object Rva)
"$($rows.Count) exports"
$i = 0; foreach ($r in $rows) { if ($r.Name -eq $Near) { break }; $i++ }
if ($i -ge $rows.Count) { "not found: $Near"; $out | Select-String 'NLG' | ForEach-Object { $_.Line }; $i = $rows.Count - 1 }
$rows[[Math]::Max(0, $i - 4)..[Math]::Min($rows.Count - 1, $i + 6)] | ForEach-Object { '{0:X8} {1}' -f $_.Rva, $_.Name }
