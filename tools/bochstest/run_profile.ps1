# Profile run: boot the container with the heartbeat-enabled driver, sample the
# cumulative exit counter over time, then kill Bochs.  Writes a small summary.
$root = 'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace'
Set-Location $root
$env:BX_LOADFILE = "$root\bochstest\lb_ep.bin"
$com1 = "$root\bochstest\com1_st.out"
Remove-Item $com1 -ErrorAction SilentlyContinue
$p = Start-Process -FilePath "$root\edkenv\Bochs\bochs\obj-release\bochs.exe" `
     -ArgumentList @('-q','-unlock','-f',"$root\bochstest\bc_fast.txt") `
     -PassThru -NoNewWindow `
     -RedirectStandardOutput "$root\bochstest\prof.out.txt" `
     -RedirectStandardError  "$root\bochstest\prof.err.txt"
$t0 = Get-Date
$rows = @()
foreach ($s in 20,50,80,110,140,170,198) {
  $wait = $s - [int]((Get-Date) - $t0).TotalSeconds
  if ($wait -gt 0) { Start-Sleep -Seconds $wait }
  $alive = -not $p.HasExited
  $len = if (Test-Path $com1) { (Get-Item $com1).Length } else { 0 }
  $last = if (Test-Path $com1) { (Get-Content $com1 -Tail 1) } else { '' }
  $rows += ("t={0,3}s alive={1} bytes={2,9} last=[{3}]" -f $s, $alive, $len, $last)
}
$killed = $false
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; Start-Sleep -Seconds 2; $killed = $true }
$rows += "killed=$killed final_bytes=$((Get-Item $com1).Length)"
$rows | Set-Content "$root\bochstest\prof.summary.txt"
