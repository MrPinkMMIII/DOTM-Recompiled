# Post-codegen pass (rebuild.ps1 runs it after every codegen; idempotent): the guest's cache prefetch hints
# become host prefetches. The SDK's codegen drops dcbt / dcbtst (only the comment line is left). UE3's
# render and game threads walk pointer-linked lists (draw lists, octrees, particle data) and the Xbox 360
# build prefetches the element it will need a few iterations ahead - the hardware prefetcher of a PC cannot
# guess such addresses, so the loops wait for memory instead. After every
#     // dcbt rA,rB        (rA = r0 means 0)
# the pass inserts
#     REX_PREFETCH(ctx.rA.u32 + ctx.rB.u32);
# REX_PREFETCH is defined by tools\patch_pch.ps1 (CMake TF3_PREFETCH=OFF makes it empty). A prefetch never
# faults and changes no guest state.
param([Parameter(Mandatory=$true)][string]$Generated)

if (-not ('DcbtPass' -as [type])) {
    Add-Type -TypeDefinition @'
using System; using System.Collections.Generic; using System.IO; using System.Text; using System.Text.RegularExpressions;
public static class DcbtPass {
  static readonly Regex Dcbt = new Regex(@"^\t// dcbt(st)? r(\d+),r(\d+)\s*$", RegexOptions.Compiled);
  // Returns {dcbt lines, inserted}.
  public static int[] ProcessFile(string path) {
    var lines = File.ReadAllLines(path);
    var output = new List<string>(lines.Length + 64);
    int found = 0, inserted = 0;
    for (int i = 0; i < lines.Length; i++) {
      output.Add(lines[i]);
      var m = Dcbt.Match(lines[i]);
      if (!m.Success) continue;
      found++;
      if (i + 1 < lines.Length && lines[i + 1].StartsWith("\tREX_PREFETCH(")) continue;
      int ra = int.Parse(m.Groups[2].Value), rb = int.Parse(m.Groups[3].Value);
      output.Add(ra == 0 ? "\tREX_PREFETCH(ctx.r" + rb + ".u32);"
                         : "\tREX_PREFETCH(ctx.r" + ra + ".u32 + ctx.r" + rb + ".u32);");
      inserted++;
    }
    if (inserted > 0) File.WriteAllLines(path, output.ToArray(), new UTF8Encoding(false));
    return new int[] { found, inserted };
  }
}
'@
}
$found = 0; $inserted = 0; $files = 0
foreach ($f in Get-ChildItem $Generated -Filter '*_recomp.*.cpp') {
    $r = [DcbtPass]::ProcessFile($f.FullName)
    $found += $r[0]; $inserted += $r[1]; if ($r[1]) { $files++ }
}
"dcbt_pass: $found dcbt hints, $inserted prefetches inserted in $files files"
