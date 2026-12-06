# Break in the Bochs remote debugger when the processor resumes from S3.
# The resume continuation (the address S3VmxReArm returns to in the boot-script
# executor) was measured by the driver's own post-relaunch diagnostic:
#   caller=0x3EB3FDC3  in the run that produced bochstest\com2_st.s3_rsp0.out
# We set a physical breakpoint there, run, and poll until it is hit.

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$addr = if ($args.Count -ge 1) { $args[0] } else { "0x3EB3FDC3" }

Invoke-Expression (Get-Content "$root\bochstest\dbgclient.ps1" -Raw)

$env:BX_DBG_REMOTE = '1'
$env:BX_LOADFILE = "$root\bochstest\lb_s3f.bin"
$bochs = "$root\edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = "$root\bochstest\bc_fast.txt"
$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-debugger", "-f", "`"$cfg`"") -PassThru -NoNewWindow `
        -RedirectStandardOutput "$root\bochstest\dbgS3.out.txt" -RedirectStandardError "$root\bochstest\dbgS3.err.txt"
Write-Output "BOCHS_PID=$($p.Id) addr=$addr"
Start-Sleep -Seconds 5

# initial prompt
$r = Clean-BochsText (Send-BochsDbg 'r' -readWaitMs 1200 -maxMs 6000)
Write-Output ("initial: " + (($r -split "`n" | Select-String 'rip:').Line))

$bp = Clean-BochsText (Send-BochsDbg ("pb $addr") -readWaitMs 900 -maxMs 6000)
Write-Output ("bp: " + (($bp -split "`n" | Select-Object -First 1)))
Continue-BochsDbg -lingerMs 200 | Out-Null

$hit = $false
for ($i = 1; $i -le 40; $i++) {
    Start-Sleep -Seconds 8
    $t = Clean-BochsText (Send-BochsDbg 'r' -readWaitMs 1000 -maxMs 6000)
    if ($t -match 'RUNNING' -or $t.Length -eq 0) {
        if ($i % 5 -eq 0) { Write-Output ("poll $i running (com1=" + (Get-Item "$root\bochstest\com1_st.out").Length + ")") }
        continue
    }
    $rip = (($t -split "`n" | Select-String '^rip:').Line -replace '\s+', ' ')
    Write-Output ("STOP $i : " + $rip)
    if ($rip -match '3eb3fdc3') { $hit = $true; break }
    Continue-BochsDbg -lingerMs 200 | Out-Null
}
Write-Output "HIT=$hit"
if ($hit) {
    $regs = Clean-BochsText (Send-BochsDbg 'r' -readWaitMs 1000 -maxMs 6000)
    ($regs -split "`n" | Select-Object -First 24) | ForEach-Object { "|R| $_" }
    $u = Clean-BochsText (Send-BochsDbg 'u /8 0x3EB3FDC3' -readWaitMs 1000 -maxMs 6000)
    ($u -split "`n" | Select-Object -First 9) | ForEach-Object { "|U| $_" }
}
