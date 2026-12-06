# normalize_ascii.ps1 -- rewrite a UTF-8 text file as pure ASCII.
# Built from code points so this script itself stays ASCII.
param([Parameter(Mandatory = $true)][string]$Path)
$t = [IO.File]::ReadAllText((Resolve-Path $Path), [Text.Encoding]::UTF8)
$map = @{
    0x2014 = '--'; 0x2013 = '-'; 0x2265 = '>='; 0x2264 = '<='
    0x00D7 = 'x';  0x2192 = '->'; 0x2026 = '...'
    0x201C = '"';  0x201D = '"';  0x2018 = "'"; 0x2019 = "'"
    0x00B1 = '+/-'; 0x00B7 = '.'; 0x00A0 = ' '
}
foreach ($k in $map.Keys) { $t = $t.Replace([string][char]$k, [string]$map[$k]) }
# anything still non-ASCII becomes '?'
$sb = New-Object System.Text.StringBuilder
foreach ($ch in $t.ToCharArray()) {
    if ([int]$ch -lt 128) { [void]$sb.Append($ch) } else { [void]$sb.Append('?') }
}
[IO.File]::WriteAllText((Resolve-Path $Path), $sb.ToString(), [Text.Encoding]::ASCII)
$bytes = [IO.File]::ReadAllBytes((Resolve-Path $Path))
"non-ascii now = {0} of {1} bytes" -f @($bytes | Where-Object { $_ -gt 127 }).Count, $bytes.Count
