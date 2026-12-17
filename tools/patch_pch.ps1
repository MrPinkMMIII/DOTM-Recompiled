# Post-codegen patch of generated\default\foobar_pch.h (rebuild.ps1 runs it after every codegen; idempotent).
#
# TF3_FLAT_MEMORY: every guest memory access of the generated code computes
#     base + address + (address >= 0xE0000000 ? 0x1000 : 0)
# because on Windows (64 KB allocation granularity, also under Wine) the runtime maps the guest's
# "physical 4 KB pages" range 0xE0000000-0xFFFFFFFF one page lower than it should be. That is a compare, a
# select and an add in front of every load and store of the game. This game only reaches that range through
# allocations (MmAllocatePhysicalMemoryEx with 4 KB pages, the runtime's own physical system allocations:
# ~20 MB), and src\tf3_patches.cpp makes the runtime hand those out from the 64 KB-page physical range
# 0xA0000000 instead, so nothing is left above 0xE0000000 and the offset is never needed:
#   TF3_FLAT_MEMORY=1  no offset (the fast build)
#   TF3_FLAT_MEMORY=2  verification build: the offset as before, and every access above 0xE0000000 is
#                      reported through tf3_e0_access() - there must be none
#   not defined / 0    the SDK's original macro
# REX_PREFETCH: the guest's dcbt hints as host prefetches (tools\dcbt_pass.ps1 inserts the calls).
param([Parameter(Mandatory=$true)][string]$Project)

$path = Join-Path $Project 'generated\default\foobar_pch.h'
$text = [IO.File]::ReadAllText($path)
if ($text.Contains('TF3_FLAT_MEMORY')) { "patch_pch: $path already patched"; return }

$old = @'
#if REX_PLATFORM_WIN32 || (REX_PLATFORM_MAC && REX_ARCH_ARM64)
#define REX_PHYS_HOST_OFFSET(addr) (((u32)(addr) >= 0xE0000000u) ? 0x1000u : 0u)
#else
#define REX_PHYS_HOST_OFFSET(addr) 0u
#endif
'@
$new = @'
// TF3 (tools\patch_pch.ps1): see that script for TF3_FLAT_MEMORY.
#if defined(TF3_FLAT_MEMORY) && TF3_FLAT_MEMORY == 1
#define REX_PHYS_HOST_OFFSET(addr) 0u
#elif defined(TF3_FLAT_MEMORY) && TF3_FLAT_MEMORY == 2
extern "C" unsigned tf3_e0_access(unsigned addr);
#define REX_PHYS_HOST_OFFSET(addr) (((u32)(addr) >= 0xE0000000u) ? tf3_e0_access((u32)(addr)) : 0u)
#elif REX_PLATFORM_WIN32 || (REX_PLATFORM_MAC && REX_ARCH_ARM64)
#define REX_PHYS_HOST_OFFSET(addr) (((u32)(addr) >= 0xE0000000u) ? 0x1000u : 0u)
#else
#define REX_PHYS_HOST_OFFSET(addr) 0u
#endif

// TF3 (tools\dcbt_pass.ps1): a guest dcbt as a host prefetch. Never faults; TF3_PREFETCH=0 turns it off.
#if !defined(TF3_PREFETCH) || TF3_PREFETCH
#define REX_PREFETCH(x) __builtin_prefetch(base + (u32)(x) + REX_PHYS_HOST_OFFSET(x))
#else
#define REX_PREFETCH(x) ((void)0)
#endif
'@
$old = $old -replace "`r`n", "`n"; $new = $new -replace "`r`n", "`n"
$nl = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
$norm = $text -replace "`r`n", "`n"
if (-not $norm.Contains($old)) { throw "patch_pch: REX_PHYS_HOST_OFFSET block not found in $path (SDK template changed?)" }
$norm = $norm.Replace($old, $new)
[IO.File]::WriteAllText($path, ($norm -replace "`n", $nl), (New-Object Text.UTF8Encoding $false))
"patch_pch: patched $path"
