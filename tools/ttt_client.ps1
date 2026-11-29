#
# 井字棋 PC 客户端（PowerShell 5.1）
#
# 板子是 TCP 服务端，这个脚本当客户端连上去跟板子对下。
# 板子上的人执 X，你执 O。
#
# 用法：
#   .\ttt_client.ps1                       # 默认连 192.168.8.116:9009
#   .\ttt_client.ps1 -Server 192.168.8.116
#   .\ttt_client.ps1 -Server 192.168.8.116 -Port 9009
#
# 协议（纯文本，一行一条）：
#   板子 -> PC : HELLO RK3568 X
#                STATE <9 个字符> <轮到谁> <结果>
#                格子字符：X / O / .（空），轮到谁：1=X 2=O，结果：0 进行中 1 X胜 2 O胜 3 平
#   PC -> 板子 : HELLO 名字 / MOVE 0~8 / RESET
#
# 想手工验证协议也可以直接用 telnet 连 9009，敲 "MOVE 4" 试试。
#

param(
    [string]$Server = "192.168.8.116",
    [int]$Port = 9009,
    [string]$Name = "PC"
)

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

Write-Host ("连接 {0}:{1} ..." -f $Server, $Port) -ForegroundColor Cyan

$client = New-Object System.Net.Sockets.TcpClient
try {
    $client.Connect($Server, $Port)
} catch {
    Write-Host ("连不上：{0}" -f $_.Exception.Message) -ForegroundColor Red
    Write-Host "先确认板子和 PC 在同一网段，且板子上的 demo 已经起来。" -ForegroundColor Yellow
    exit 1
}

$ns = $client.GetStream()
$reader = New-Object System.IO.StreamReader($ns)
$writer = New-Object System.IO.StreamWriter($ns)
$writer.AutoFlush = $true

Write-Host "已连接。你执 O，板子上的人执 X。" -ForegroundColor Green

$cells = "........."
$myTurn = $false
$over = $false

while ($true) {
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

    if ($line.StartsWith("STATE ")) {
        $p = $line.Split(' ')
        if ($p.Count -lt 4) { continue }

        $cells = $p[1]
        $turn = $p[2]
        $res = $p[3]

        Show-Board $cells

        $text = Result-Text $res
        if ($null -ne $text) {
            $over = $true
            Write-Host ("结果：{0}" -f $text) -ForegroundColor Magenta
        } else {
            $over = $false
            $myTurn = ($turn -eq "2")
            if ($myTurn) {
                Write-Host "轮到你落子。" -ForegroundColor Cyan
            } else {
                Write-Host "等板子落子 ..." -ForegroundColor DarkGray
            }
        }
        continue
    }

    Write-Host ("板子：{0}" -f $line) -ForegroundColor DarkGray

    if ($over) {
        $cmd = Read-Host "按回车开新局（输入 q 退出）"
        if ($cmd -eq "q") { break }
        $writer.WriteLine("RESET")
        $over = $false
        continue
    }

    if ($myTurn) {
        $cmd = Read-Host "落子位置 0-8（q 退出）"

        if ($cmd -eq "q") { break }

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
        $myTurn = $false
    }
}

$writer.Close()
$reader.Close()
$ns.Close()
$client.Close()

Write-Host "已退出。" -ForegroundColor DarkGray