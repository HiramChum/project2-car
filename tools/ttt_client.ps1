# 井字棋 PC 客户端（PowerShell 5.1）
#
# 板子是 TCP 服务端，这个脚本当客户端连上去跟板子对下。
# 板子上的人执 X，你执 O。
#
# 用法：
#   .\ttt_client.ps1                       # 连 192.168.64.3，端口自动扫描 9010~9019
#   .\ttt_client.ps1 -Server 192.168.64.3
#   .\ttt_client.ps1 -Server 192.168.64.3 -Port 9013
#
# 协议（纯文本，一行一条）：
#   板子 -> PC : HELLO RK3568 X
#                STATE <9 个字符> <轮到谁> <结果>
#                格子字符：X / O / .（空），轮到谁：1=X 2=O，结果：0 进行中 1 X胜 2 O胜 3 平
#   PC -> 板子 : HELLO 名字 / MOVE 0~8 / RESET
#
# 想手工验证协议也可以直接用 telnet 连 9010，敲 "MOVE 4" 试试。
#

param(
    [string]$Server = "192.168.64.3",
    [int]$Port = 0,
    [string]$Name = "PC"
)

$PortStart = 9010
$PortCount = 10

$ErrorActionPreference = "Stop"

function Show-Board([string]$cells) {
    Write-Host ""
    for ($r = 0; $r -lt 3; $r++) {
        Write-Host -NoNewline "   "
        for ($c = 0; $c -lt 3; $c++) {
            $i = $r * 3 + $c
            $ch = [string]$cells[$i]
            $color = "DarkGray"
            if ($ch -eq 'X') { $color = "Yellow" }
            elseif ($ch -eq 'O') { $color = "Cyan" }
            elseif ($ch -eq '.') { $ch = "$i" }
            Write-Host -NoNewline (" {0} " -f $ch) -ForegroundColor $color
            if ($c -lt 2) { Write-Host -NoNewline "|" }
        }
        Write-Host ""
        if ($r -lt 2) { Write-Host "   ---+---+---" }
    }
    Write-Host ""
}

function Result-Text([string]$code) {
    switch ($code) {
        "1" { return "板子赢了" }
        "2" { return "你赢了" }
        "3" { return "平局" }
        default { return $null }
    }
}

# 连上不算数，得先收到板子的 HELLO 才认定是井字棋服务。
# 别的进程占着端口也能完成三次握手，光看"已连接"会误判。
function Open-Game([string]$ip, [int]$p, [int]$waitMs) {
    $c = New-Object System.Net.Sockets.TcpClient
    try {
        $ar = $c.BeginConnect($ip, $p, $null, $null)
        if (-not $ar.AsyncWaitHandle.WaitOne($waitMs)) { $c.Close(); return $null }
        $c.EndConnect($ar)
    } catch {
        $c.Close()
        return $null
    }

    $ns = $c.GetStream()
    $ns.ReadTimeout = 800
    $rd = New-Object System.IO.StreamReader($ns)
    $wr = New-Object System.IO.StreamWriter($ns)
    $wr.AutoFlush = $true

    $first = $null
    try { $first = $rd.ReadLine() } catch { $first = $null }

    if ($null -eq $first -or -not $first.StartsWith("HELLO ")) {
        $c.Close()
        return $null
    }

    $ns.ReadTimeout = -1
    return [pscustomobject]@{ Client = $c; Reader = $rd; Writer = $wr; First = $first }
}

$conn = $null
$PortReq = $Port

if ($PortReq -le 0) {
    Write-Host ("扫描 {0} 上的 {1}~{2} ..." -f $Server, $PortStart, ($PortStart + $PortCount - 1)) -ForegroundColor Cyan
    foreach ($p in $PortStart..($PortStart + $PortCount - 1)) {
        $conn = Open-Game $Server $p 300
        if ($null -ne $conn) { $Port = $p; break }
    }
} else {
    Write-Host ("连接 {0}:{1} ..." -f $Server, $PortReq) -ForegroundColor Cyan
    $conn = Open-Game $Server $PortReq 1500
}

if ($null -eq $conn) {
    if ($PortReq -le 0) {
        Write-Host ("{0}~{1} 都没找到井字棋服务。" -f $PortStart, ($PortStart + $PortCount - 1)) -ForegroundColor Red
    } else {
        Write-Host ("{0}:{1} 没有井字棋服务。" -f $Server, $PortReq) -ForegroundColor Red
    }
    Write-Host "可能原因：板子上跑的 demo 还是旧版本（端口写死 9009），或者这个端口被别的进程占着。" -ForegroundColor Yellow
    Write-Host "板子界面上「本机 IP : 端口」那行会显示真正在用的端口，照着连就行。" -ForegroundColor Yellow
    exit 1
}

$client = $conn.Client
$reader = $conn.Reader
$writer = $conn.Writer

Write-Host ("已连接 {0}:{1}，你执 O，板子上的人执 X。" -f $Server, $Port) -ForegroundColor Green
Write-Host ("板子：{0}" -f $conn.First) -ForegroundColor DarkGray
$writer.WriteLine("HELLO $Name")

$cells = "........."
$myTurn = $false
$over = $false

$quit = $false

while (-not $quit) {
    $line = $reader.ReadLine()

    if ($null -eq $line) {
        Write-Host "对端断开连接。" -ForegroundColor Red
        break
    }

    if ($line.StartsWith("HELLO ")) {
        Write-Host ("板子：{0}" -f $line) -ForegroundColor DarkGray
        $writer.WriteLine("HELLO $Name")
        continue
    }

    if (-not $line.StartsWith("STATE ")) {
        Write-Host ("板子：{0}" -f $line) -ForegroundColor DarkGray
        continue
    }

    $p = $line.Split(' ')
    if ($p.Count -lt 4) { continue }

    $cells = $p[1]
    $turn = $p[2]
    $res = $p[3]

    Show-Board $cells

    $text = Result-Text $res

    if ($null -ne $text) {
        Write-Host ("结果：{0}" -f $text) -ForegroundColor Magenta

        $cmd = Read-Host "按回车开新局（输入 q 退出）"

        if ($cmd -eq "q") {
            $quit = $true
        } else {
            $writer.WriteLine("RESET")
        }
        continue
    }

    if ($turn -ne "2") {
        Write-Host "等板子落子 ..." -ForegroundColor DarkGray
        continue
    }

    Write-Host "轮到你落子。" -ForegroundColor Cyan

    while ($true) {
        $cmd = Read-Host "落子位置 0-8（q 退出）"

        if ($cmd -eq "q") {
            $quit = $true
            break
        }

        $idx = 0

        if (-not [int]::TryParse($cmd, [ref]$idx) -or $idx -lt 0 -or $idx -gt 8) {
            Write-Host "输入不合法，要 0~8 的数字。" -ForegroundColor Red
            continue
        }

        if ($cells[$idx] -ne '.') {
            Write-Host "这个格子已经有子了。" -ForegroundColor Red
            continue
        }

        $writer.WriteLine("MOVE $idx")
        break
    }
}
$writer.Close()
$reader.Close()
$client.Close()

Write-Host "已退出。" -ForegroundColor DarkGray