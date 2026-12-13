param([Parameter(Mandatory=$true)][string]$Path, [int]$Max=60)
$ErrorActionPreference='Stop'
function FourCC([uint32]$v){
  $s = [string]([char](($v -shr 24)-band 0xFF)) + [char](($v -shr 16)-band 0xFF) + [char](($v -shr 8)-band 0xFF) + [char](($v)-band 0xFF)
  return ($s -replace '[^\x20-\x7E]','.')
}
$body = [System.IO.File]::ReadAllBytes($Path)
$n = $body.Length
$pos = 0; $count = 0
[Console]::WriteLine("== $([System.IO.Path]::GetFileName($Path))  ($n bytes) ==")
while ($pos + 16 -le $n -and $count -lt $Max) {
  $chk=$body[$pos]; $op=$body[$pos+1]
  $fl=[BitConverter]::ToUInt16($body,$pos+2)
  $a=[BitConverter]::ToUInt32($body,$pos+4)
  $l=[BitConverter]::ToUInt32($body,$pos+8)
  $d=[BitConverter]::ToUInt32($body,$pos+12)
  $sum=90; for($k=1;$k -lt 16;$k++){$sum=($sum+$body[$pos+$k])-band 0xFF}
  $ck= if($sum -eq $chk){'ok'}else{"BAD"}
  $pfx="[{0:X6}] ck={1}" -f $pos,$ck
  switch($op){
    0 { [Console]::WriteLine("$pfx NOP"); $pos+=16 }
    1 { [Console]::WriteLine(("$pfx TAG id='{0}' len=0x{1:X}blk flags=0x{2:X}" -f (FourCC $a),$l,$d)); $pos+=16 }
    2 { $pad=[int][math]::Ceiling($l/16.0)*16
        [Console]::WriteLine(("$pfx LOAD addr=0x{0:X8} len=0x{1:X} crc=0x{2:X8}" -f $a,$l,$d)); $pos+=16+$pad }
    3 { [Console]::WriteLine(("$pfx FILL addr=0x{0:X8} len=0x{1:X} pat=0x{2:X8}" -f $a,$l,$d)); $pos+=16 }
    4 { [Console]::WriteLine(("$pfx JUMP addr=0x{0:X8} arg=0x{1:X8} fl=0x{2:X}" -f $a,$d,$fl)); $pos+=16 }
    5 { [Console]::WriteLine(("$pfx CALL addr=0x{0:X8} arg=0x{1:X8} fl=0x{2:X}" -f $a,$d,$fl)); $pos+=16 }
    6 { [Console]::WriteLine(("$pfx MODE mode=0x{0:X8}" -f $d)); $pos+=16 }
    default { [Console]::WriteLine(("$pfx UNKNOWN op=0x{0:X2} a=0x{1:X8} l=0x{2:X} d=0x{3:X8} -> stop" -f $op,$a,$l,$d)); break }
  }
  $count++
}
[Console]::WriteLine("(stopped at pos 0x$($pos.ToString('X')) after $count instrs)")
