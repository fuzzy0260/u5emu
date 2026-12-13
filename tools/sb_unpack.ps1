param(
  [Parameter(Mandatory=$true)][string]$Path,
  [string]$OutDir = $null
)

$ErrorActionPreference = 'Stop'

function New-Aes($key, $iv) {
  $a = [System.Security.Cryptography.Aes]::Create()
  $a.KeySize = 128; $a.Mode = 'CBC'; $a.Padding = 'None'
  $a.Key = $key; $a.IV = $iv
  return $a
}

function Dec-CBC($key, $iv, [byte[]]$data) {
  if ($data.Length % 16 -ne 0) { throw "data not multiple of 16: $($data.Length)" }
  $a = New-Aes $key $iv
  $d = $a.CreateDecryptor()
  return $d.TransformFinalBlock($data, 0, $data.Length)
}

function FourCC([uint32]$v) {
  $c3 = [char](($v -shr 24) -band 0xFF)
  $c2 = [char](($v -shr 16) -band 0xFF)
  $c1 = [char](($v -shr 8)  -band 0xFF)
  $c0 = [char](($v)         -band 0xFF)
  $s = "$c3$c2$c1$c0"
  return ($s -replace '[^\x20-\x7E]','.')
}

$b = [System.IO.File]::ReadAllBytes($Path)
$name = [System.IO.Path]::GetFileNameWithoutExtension($Path)
if (-not $OutDir) { $OutDir = Join-Path ([System.IO.Path]::GetDirectoryName($Path)) ("_dec_" + $name) }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$nrKeys     = [BitConverter]::ToUInt16($b,0x28)
$nrSections = [BitConverter]::ToUInt16($b,0x2E)
$headerSize = [BitConverter]::ToUInt16($b,0x2C)
$imageBlocks= [BitConverter]::ToUInt32($b,0x1C)
$firstBootTag = [BitConverter]::ToUInt32($b,0x20)
$firstBootSec = [BitConverter]::ToUInt32($b,0x24)

Write-Output ("FILE $name  size=$($b.Length)  image_bytes=$($imageBlocks*16)")
Write-Output ("nr_keys=$nrKeys nr_sections=$nrSections first_boot_tag=0x$($firstBootTag.ToString('X')) first_boot_sec=0x$($firstBootSec.ToString('X'))")

# recover DEK with zero key
$zero = New-Object byte[] 16
$iv0  = $b[0..15]
$dictOff = 96 + 16*$nrSections
$encKey = $b[($dictOff+16)..($dictOff+31)]
$dek = Dec-CBC $zero $iv0 $encKey
Write-Output ("DEK = " + (($dek | % { $_.ToString('X2') }) -join ''))
Write-Output ""

# parse section table
$sections = @()
for ($i=0; $i -lt $nrSections; $i++) {
  $o = 0x60 + 16*$i
  $id   = [BitConverter]::ToUInt32($b,$o)
  $off  = [BitConverter]::ToUInt32($b,$o+4)
  $sz   = [BitConverter]::ToUInt32($b,$o+8)
  $fl   = [BitConverter]::ToUInt32($b,$o+12)
  $boot = ($fl -band 1) -ne 0
  $clear= ($fl -band 2) -ne 0
  $enc  = (-not $clear) -and ($nrKeys -gt 0)
  $sections += [pscustomobject]@{ idx=$i; id=$id; name=(FourCC $id); off=$off; size=$sz; flags=$fl; boot=$boot; clear=$clear; enc=$enc }
  Write-Output ("SECTION[$i] '$(FourCC $id)' off=0x$($off.ToString('X')) size=0x$($sz.ToString('X')) blocks flags=0x$($fl.ToString('X')) boot=$boot clear=$clear enc=$enc  file_off=0x$(($off*16).ToString('X')) bytes=$($sz*16)")
}
Write-Output ""

function Parse-Boot([byte[]]$body, [string]$secname) {
  # body = decrypted section body (instructions)
  $pos = 0
  $n = $body.Length
  $loads = @()
  while ($pos + 16 -le $n) {
    $chk = $body[$pos]
    $op  = $body[$pos+1]
    $fl  = [BitConverter]::ToUInt16($body,$pos+2)
    $a   = [BitConverter]::ToUInt32($body,$pos+4)
    $l   = [BitConverter]::ToUInt32($body,$pos+8)
    $d   = [BitConverter]::ToUInt32($body,$pos+12)
    # verify checksum
    $sum = 90
    for ($k=1; $k -lt 16; $k++) { $sum = ($sum + $body[$pos+$k]) -band 0xFF }
    $ck = if ($sum -eq $chk) { "ok" } else { "BAD($($sum.ToString('X2'))!=$($chk.ToString('X2')))" }
    switch ($op) {
      0 { Write-Output ("  [$($pos.ToString('X6'))] NOP") ; $pos += 16 }
      1 { Write-Output ("  [$($pos.ToString('X6'))] TAG id='$(FourCC $a)' len=0x$($l.ToString('X')) blk flags=0x$($d.ToString('X')) chk=$ck") ; $pos += 16 }
      2 {
          $padded = [int][math]::Ceiling($l/16.0)*16
          Write-Output ("  [$($pos.ToString('X6'))] LOAD addr=0x$($a.ToString('X8')) len=0x$($l.ToString('X')) crc=0x$($d.ToString('X8')) chk=$ck")
          $loads += [pscustomobject]@{ addr=$a; off=($pos+16); len=$l }
          $pos += 16 + $padded
        }
      3 { Write-Output ("  [$($pos.ToString('X6'))] FILL addr=0x$($a.ToString('X8')) len=0x$($l.ToString('X')) pattern=0x$($d.ToString('X8')) chk=$ck") ; $pos += 16 }
      4 { Write-Output ("  [$($pos.ToString('X6'))] JUMP addr=0x$($a.ToString('X8')) arg=0x$($d.ToString('X8')) flags=0x$($fl.ToString('X')) chk=$ck") ; $pos += 16 }
      5 { Write-Output ("  [$($pos.ToString('X6'))] CALL addr=0x$($a.ToString('X8')) arg=0x$($d.ToString('X8')) flags=0x$($fl.ToString('X')) chk=$ck") ; $pos += 16 }
      6 { Write-Output ("  [$($pos.ToString('X6'))] MODE mode=0x$($d.ToString('X8')) chk=$ck") ; $pos += 16 }
      default { Write-Output ("  [$($pos.ToString('X6'))] UNKNOWN op=0x$($op.ToString('X2')) chk=$ck -> stop") ; break }
    }
  }
  return $loads
}

foreach ($s in $sections) {
  $fileOff = $s.off * 16
  $byteLen = $s.size * 16
  $raw = New-Object byte[] $byteLen
  [Array]::Copy($b, $fileOff, $raw, 0, $byteLen)
  if ($s.enc) {
    $dec = Dec-CBC $dek $iv0 $raw
  } else {
    $dec = $raw
  }
  $outFile = Join-Path $OutDir ("sec{0}_{1}.bin" -f $s.idx, ($s.name -replace '[^A-Za-z0-9]','_'))
  [System.IO.File]::WriteAllBytes($outFile, $dec)
  Write-Output ("--- decrypted SECTION[$($s.idx)] '$($s.name)' -> $([System.IO.Path]::GetFileName($outFile)) ($($dec.Length) bytes) boot=$($s.boot) ---")
  if ($s.boot) {
    $loads = Parse-Boot $dec $s.name
    # dump each LOAD payload as separate file for disassembly
    foreach ($ld in $loads) {
      if ($ld.len -gt 0 -and ($ld.off + $ld.len) -le $dec.Length) {
        $seg = New-Object byte[] $ld.len
        [Array]::Copy($dec, $ld.off, $seg, 0, $ld.len)
        $segFile = Join-Path $OutDir ("sec{0}_{1}_load_{2}.bin" -f $s.idx, ($s.name -replace '[^A-Za-z0-9]','_'), $ld.addr.ToString('X8'))
        [System.IO.File]::WriteAllBytes($segFile, $seg)
      }
    }
  }
  Write-Output ""
}
Write-Output "DONE. Output in: $OutDir"
