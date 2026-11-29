#
# 弹球 PC 客户端（PowerShell 5.1）
#
# 板子是 UDP 服务端（9008 端口），这个脚本同时干两件事：
#   1. 观战：收板子 20Hz 推上来的球和球拍位置，画成一条字符画面
#   2. 遥控：把方向键算出来的球拍目标位置发回去，接管板子上的球拍
#
# 用法：
#   .\pinball_client.ps1                          # 默认连 192.168.8.116
#   .\pinball_client.ps1 -Server 192.168.8.116
#   .\pinball_client.ps1 -Server 192.168.8.116 -Rate 20
#
# 操作：← → 移动球拍，空格退出
#
# 协议（UDP，明文，一行一条）：
#   PC -> 板子 : JOIN 名字
#                POS <0~1000>      球拍目标位置，逻辑坐标
#                PING / BYE
#   板子 -> PC : OK pinball
#                PONG
#                STATE <seq> <bx> <by> <px> <score> <lives> <level> <live>
#
# 为什么这条链路用 UDP 而不是 TCP：
#   POS 是"目标位置"，每秒 20 条，丢一条 50ms 后就被下一条盖掉，
#   STATE 是"当前画面"，丢一帧也就是画面顿一下。
#   这种"过期即废"的数据，重传没有意义 —— TCP 把过期的位置补发过来，
#   只会让板子按 100ms 前的位置去动球拍，延迟反而更大。
#

param(
    [string]$Server = "192.168.8.116",
    [int]$Port = 9008,
    [string]$Name = "PC",
    [int]$Rate = 20
)

$ErrorActionPreference = "Stop"

function Limit([double]$v, [double]$lo, [double]$hi) {
    if ($v -lt $lo) { return $lo }
    if ($v -gt $hi) { return $hi }
    return $v
}

# 用一条字符线把场地压扁显示：. 是空，= 是球拍，O 是球
function Draw([double]$bx, [double]$px) {
    $cols = 48
    $line = ("." * $cols).ToCharArray()

    $p1 = [int]((($px - 90) / 1000.0) * ($cols - 1))
    $p2 = [int]((($px + 90) / 1000.0) * ($cols - 1))

    if ($p1 -lt 0) { $p1 = 0 }
    if ($p2 -gt ($cols - 1)) { $p2 = $cols - 1 }

    for ($i = $p1; $i -le $p2; $i++) { $line[$i] = [char]'=' }

    $bc = [int](($bx / 1000.0) * ($cols - 1))
    if ($bc -lt 0) { $bc = 0 }
    if ($bc -gt ($cols - 1)) { $bc = $cols - 1 }
    $line[$bc] = [char]'O'

    return -join $line
}

$udp = New-Object System.Net.Sockets.UdpClient
$udp.Connect($Server, $Port)

$remote = $null
$hello  = "JOIN $Name"
[void]$udp.Send([System.Text.Encoding]::ASCII.GetBytes($hello), $hello.Length)

Write-Host ""
Write-Host "弹球遥控端  ->  ${Server}:${Port}"
Write-Host "方向键移动球拍，空格退出。等板子回 STATE ..."
Write-Host ""

$px      = 500.0
$tx      = 0
$rx      = 0
$lost    = 0
$seqLast = -1
$score   = 0
$lives   = 0
$level   = 0
$bx      = 500.0
$by      = 300.0
$haveState = $false
$running = $true
$lastSend = [DateTime]::MinValue

while ($running) {

    # ---- 键盘：按住会连续产生事件，正好当连发用 ----
    try {
        while ([Console]::KeyAvailable) {
            $k = [Console]::ReadKey($true)

            switch ($k.Key) {
                "LeftArrow"  { $px -= 55 }
                "A"          { $px -= 55 }
                "RightArrow" { $px += 55 }
                "D"          { $px += 55 }
                "Spacebar"   { $running = $false }
            }
        }
    } catch { }

    $px = Limit $px 90 910

    # ---- 按 Rate 的频率发 POS ----
    $now = [DateTime]::Now

    if (($now - $lastSend).TotalMilliseconds -ge (1000 / $Rate)) {
        $lastSend = $now
        $pos = "POS {0:F0}" -f $px
        [void]$udp.Send([System.Text.Encoding]::ASCII.GetBytes($pos), $pos.Length)
        $tx++
    }

    # ---- 收板子推来的状态 ----
    while ($udp.Available -gt 0) {
        $data = $udp.Receive([ref]$remote)
        $line = [System.Text.Encoding]::ASCII.GetString($data).Trim()

        if ($line.StartsWith("STATE")) {
            $f = $line.Split(' ')

            if ($f.Count -ge 9) {
                $seq = [int]$f[1]

                # 序列号跳号就是丢了包。UDP 的好处就在这里：
                # 丢了能看见，而且不需要补。
                if ($seqLast -ge 0 -and $seq -gt ($seqLast + 1)) {
                    $lost += ($seq - $seqLast - 1)
                }

                $seqLast = $seq

                $bx    = [double]$f[2]
                $by    = [double]$f[3]
                $pxB   = [double]$f[4]
                $score = [int]$f[5]
                $lives = [int]$f[6]
                $level = [int]$f[7]
                $haveState = $true
            }
        }
        elseif ($line.StartsWith("OK") -or $line.StartsWith("PONG")) {
            Write-Host ("`r板子回应: " + $line + "                    ")
        }

        $rx++
    }

    if ($haveState) {
        $out = "`r" + (Draw $bx $pxB) + ("  分 {0} 命 {1} 关 {2}  发 {3} 收 {4} 丢 {5}  " -f $score, $lives, $level, $tx, $rx, $lost)
        Write-Host $out -NoNewline
    }

    Start-Sleep -Milliseconds 5
}

$bye = "BYE"
[void]$udp.Send([System.Text.Encoding]::ASCII.GetBytes($bye), $bye.Length)
$udp.Close()

Write-Host ""
Write-Host "已断开。"