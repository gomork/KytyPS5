# Dumps one thread's integer registers and the code bytes around its RIP (hex), for a guest spin loop.
# Usage: thread_regs.ps1 -ProcId <pid> -ThreadId <tid> [-Before 96] [-After 96]
param([int]$ProcId, [int]$ThreadId, [int]$Before = 96, [int]$After = 96)
$sig = @'
[DllImport("kernel32.dll")] public static extern IntPtr OpenThread(int access, bool inherit, int id);
[DllImport("kernel32.dll")] public static extern IntPtr OpenProcess(int access, bool inherit, int id);
[DllImport("kernel32.dll")] public static extern int SuspendThread(IntPtr h);
[DllImport("kernel32.dll")] public static extern int ResumeThread(IntPtr h);
[DllImport("kernel32.dll")] public static extern bool GetThreadContext(IntPtr h, IntPtr context);
[DllImport("kernel32.dll")] public static extern bool ReadProcessMemory(IntPtr p, IntPtr address, byte[] buffer, IntPtr size, out IntPtr read);
[DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
'@
$k = Add-Type -MemberDefinition $sig -Name Regs -Namespace W3 -PassThru
$th = $k::OpenThread(0x0002 -bor 0x0008 -bor 0x0040, $false, $ThreadId)
$ph = $k::OpenProcess(0x0010 -bor 0x0400, $false, $ProcId)
$raw = [Runtime.InteropServices.Marshal]::AllocHGlobal(1232 + 32)
$ctx = [IntPtr](([int64]$raw + 15) -band (-bnot 15))
for ($b = 0; $b -lt 1232; $b += 8) { [Runtime.InteropServices.Marshal]::WriteInt64($ctx, $b, 0) }
[Runtime.InteropServices.Marshal]::WriteInt32($ctx, 0x30, 0x100003)
[void]$k::SuspendThread($th)
$ok = $k::GetThreadContext($th, $ctx)
$names = 'rax','rcx','rdx','rbx','rsp','rbp','rsi','rdi','r8','r9','r10','r11','r12','r13','r14','r15','rip'
$regs = @{}
for ($i = 0; $i -lt 17; $i++) { $regs[$names[$i]] = [Runtime.InteropServices.Marshal]::ReadInt64($ctx, 0x78 + 8 * $i) }
$rip = $regs['rip']
$buf = New-Object byte[] ($Before + $After)
$read = [IntPtr]::Zero
[void]$k::ReadProcessMemory($ph, [IntPtr]($rip - $Before), $buf, [IntPtr]($Before + $After), [ref]$read)
[void]$k::ResumeThread($th)
"ok=$ok " + (($names | ForEach-Object { '{0}={1:x}' -f $_, $regs[$_] }) -join ' ')
"code at {0:x}: {1}" -f ($rip - $Before), (($buf | ForEach-Object { '{0:x2}' -f $_ }) -join '')
# What the pointer registers point at (first 32 bytes each), if readable.
foreach ($n in 'rax','rcx','rdx','rbx','rsi','rdi','r8','r9','r12','r13','r14','r15') {
    $m = New-Object byte[] 32
    if ($k::ReadProcessMemory($ph, [IntPtr]$regs[$n], $m, [IntPtr]32, [ref]$read)) { "[{0}] {1}" -f $n, (($m | ForEach-Object { '{0:x2}' -f $_ }) -join '') }
}
# The object in rbx (a C++ object the loop polls): its bytes, its vtable, the code of the vtable's entry at +0x38
# (the call the Wolverine load stall spins on), and what its pointer-looking fields point at.
function Read-Bytes([int64]$address, [int]$count) {
    $m = New-Object byte[] $count
    $r = [IntPtr]::Zero
    if ($k::ReadProcessMemory($ph, [IntPtr]$address, $m, [IntPtr]$count, [ref]$r)) { return $m }
    return $null
}
function Hex($bytes) { ($bytes | ForEach-Object { '{0:x2}' -f $_ }) -join '' }
$obj = Read-Bytes $regs['rbx'] 256
if ($obj) {
    "object at rbx {0:x}: {1}" -f $regs['rbx'], (Hex $obj)
    $vt = [BitConverter]::ToInt64($obj, 0)
    $vtb = Read-Bytes $vt 128
    if ($vtb) {
        "vtable at {0:x}: {1}" -f $vt, (Hex $vtb)
        $fn = [BitConverter]::ToInt64($vtb, 0x38)
        $code = Read-Bytes $fn 384
        if ($code) { "code of vtable+0x38 at {0:x}: {1}" -f $fn, (Hex $code) }
    }
    for ($o = 8; $o -lt 256; $o += 8) {
        $v = [BitConverter]::ToInt64($obj, $o)
        if ($v -gt 0x10000 -and $v -lt 0x7fffffffffff) {
            $t = Read-Bytes $v 64
            if ($t) { "  [rbx+0x{0:x}] -> {1:x}: {2}" -f $o, $v, (Hex $t) }
        }
    }
}
[Runtime.InteropServices.Marshal]::FreeHGlobal($raw)
[void]$k::CloseHandle($th); [void]$k::CloseHandle($ph)
