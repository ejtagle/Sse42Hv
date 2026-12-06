$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$env:BX_LOADFILE = "$root\bochstest\lb_dbg.bin"
$env:BX_DBG_REMOTE = "1"
$bochs = "$root\edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = "$root\bochstest\bc_fast.txt"
$p = Start-Process -FilePath $bochs -ArgumentList @("-q","-unlock","-debugger","-f","`"$cfg`"") -PassThru -NoNewWindow -RedirectStandardOutput "$root\bochstest\dbg_out.txt" -RedirectStandardError "$root\bochstest\dbg_err.txt"
Write-Output "BOCHS_PID=$($p.Id)"
$p.WaitForExit()
Write-Output "BOCHS_EXIT=$($p.ExitCode)"
