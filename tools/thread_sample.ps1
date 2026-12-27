# Samples one thread of a running process: RIP and the stack words that point into loaded modules (a poor man's
# stack), as module+offset. Usage: thread_sample.ps1 -ProcId <pid> -ThreadId <tid> [-Samples 6]
param([int]$ProcId, [int]$ThreadId, [int]$Samples = 6)
$sig = @'
[DllImport("kernel32.dll")] public static extern IntPtr OpenThread(int access, bool inherit, int id);
[DllImport("kernel32.dll")] public static extern IntPtr OpenProcess(int access, bool inherit, int id);
[DllImport("kernel32.dll")] public static extern int SuspendThread(IntPtr h);
[DllImport("kernel32.dll")] public static extern int ResumeThread(IntPtr h);
[DllImport("kernel32.dll")] public static extern bool GetThreadContext(IntPtr h, IntPtr context);
[DllImport("kernel32.dll")] public static extern bool ReadProcessMemory(IntPtr p, IntPtr address, byte[] buffer, IntPtr size, out IntPtr read);
[DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
'@
$k = Add-Type -MemberDefinition $sig -Name Sampler -Namespace W2 -PassThru
$proc    = Get-Process -Id $ProcId
$modules = $proc.Modules | ForEach-Object { [pscustomobject]@{ Name = $_.ModuleName; Base = [int64]$_.BaseAddress; End = [int64]$_.BaseAddress + $_.ModuleMemorySize } }
function Where-Is([int64]$address) {
    foreach ($m in $modules) { if ($address -ge $m.Base -and $address -lt $m.End) { return ('{0}+0x{1:x}' -f $m.Name, ($address - $m.Base)) } }
    return ('0x{0:x}' -f $address)
}
$th = $k::OpenThread(0x0002 -bor 0x0008 -bor 0x0040, $false, $ThreadId)   # SUSPEND_RESUME | GET_CONTEXT | QUERY_INFORMATION
$ph = $k::OpenProcess(0x0010 -bor 0x0400, $false, $ProcId)                 # VM_READ | QUERY_INFORMATION
$raw = [Runtime.InteropServices.Marshal]::AllocHGlobal(1232 + 32)
$ctx = [IntPtr](([int64]$raw + 15) -band (-bnot 15))
for ($i = 0; $i -lt $Samples; $i++) {
    for ($b = 0; $b -lt 1232; $b += 8) { [Runtime.InteropServices.Marshal]::WriteInt64($ctx, $b, 0) }
    [Runtime.InteropServices.Marshal]::WriteInt32($ctx, 0x30, 0x100003)     # CONTEXT_CONTROL | CONTEXT_INTEGER
    [void]$k::SuspendThread($th)
    $ok  = $k::GetThreadContext($th, $ctx)
    $rip = [Runtime.InteropServices.Marshal]::ReadInt64($ctx, 0xF8)
    $rsp = [Runtime.InteropServices.Marshal]::ReadInt64($ctx, 0x98)
    $buf = New-Object byte[] 4096
    $read = [IntPtr]::Zero
    [void]$k::ReadProcessMemory($ph, [IntPtr]$rsp, $buf, [IntPtr]4096, [ref]$read)
    [void]$k::ResumeThread($th)
    $frames = @()
    for ($o = 0; $o -lt 4096; $o += 8) {
        $v = [BitConverter]::ToInt64($buf, $o)
        foreach ($m in $modules) { if ($v -ge $m.Base -and $v -lt $m.End) { $frames += ('{0}+0x{1:x}' -f $m.Name, ($v - $m.Base)); break } }
    }
    "sample ${i}: ok=$ok rip=$(Where-Is $rip) rsp=0x$('{0:x}' -f $rsp)"
    "   stack words in modules: " + (($frames | Select-Object -First 40) -join ' ')
    Start-Sleep -Milliseconds 150
}
[Runtime.InteropServices.Marshal]::FreeHGlobal($raw)
[void]$k::CloseHandle($th); [void]$k::CloseHandle($ph)
