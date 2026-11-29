<#
  车机 AI 明文 HTTP 代理（PC 上跑）

  为什么需要它：
    板子只会说明文 HTTP/1.1，大模型接口全是 HTTPS。
    这个脚本在 PC 上开一个明文 HTTP 口，收到请求后转成 HTTPS 发出去，
    再把结果原样（整段 JSON，不带分块）回给板子。
    板子侧因此只需要"自己拼 HTTP + cJSON 解析"，考点不会被代理抢走。

  用法（管理员权限的 PowerShell，第一次要先加 URL 授权）：
    netsh http add urlacl url=http://+:8080/ user=Everyone

    # 真接口（智谱，模型 glm-4-flash，与固件默认一致）
    $env:AI_API_KEY = "你的key"
    .\tools\ai_proxy.ps1

    # 换 DeepSeek
    .\tools\ai_proxy.ps1 -Upstream https://api.deepseek.com/chat/completions -Key sk-xxx

    # 不连外网，纯本地假回答（先验证板子这条链路通不通）
    .\tools\ai_proxy.ps1 -Mock

  板子侧：
    AI_HOST=<PC的局域网IP> AI_PORT=8080 ./demo <聊天服务器IP> 8888
#>
param(
    [int]$Port = 8080,
    [string]$Upstream = "https://open.bigmodel.cn/api/paas/v4/chat/completions",
    [string]$Key = $env:AI_API_KEY,
    [switch]$Mock
)

$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Write-Log([string]$msg) {
    Write-Host ("[{0}] {1}" -f (Get-Date -Format "HH:mm:ss"), $msg)
}

function Send-Json($resp, [string]$json, [int]$code = 200) {
    $bytes = [Text.Encoding]::UTF8.GetBytes($json)
    $resp.StatusCode = $code
    $resp.ContentType  = "application/json; charset=utf-8"
    $resp.ContentLength64 = $bytes.Length
    $resp.OutputStream.Write($bytes, 0, $bytes.Length)
    $resp.OutputStream.Close()
}

# 从请求体里挑出最后一句 user 内容，Mock 模式下拿它拼回答
function Get-LastQuestion([string]$body) {
    try {
        $o = $body | ConvertFrom-Json
        for ($i = $o.messages.Count - 1; $i -ge 0; $i--) {
            if ($o.messages[$i].role -eq "user") { return [string]$o.messages[$i].content }
        }
    } catch { }
    return ""
}

function New-MockReply([string]$question) {
    $q = $question.Trim()
    if ($q -eq "") { $text = "我在，请说吧。" }
    elseif ($q -match "天气") { $text = "外面天不错，开车注意防晒，空调我给你调到二十四度。" }
    elseif ($q -match "导航|路线") { $text = "已经给你规划好了，走高速最快，预计二十五分钟到。" }
    elseif ($q -match "你好|在吗") { $text = "你好呀，我一直在，随时喊我。" }
    else { $text = "收到：" + $q + "。这是本地模拟回答，链路已经通了，换成真接口就是真 AI 了。" }

    $o = @{ choices = @(@{ message = @{ role = "assistant"; content = $text } }) }
    return ($o | ConvertTo-Json -Depth 8 -Compress)
}

function Invoke-Upstream([string]$body, [string]$auth) {
    $req = [Net.HttpWebRequest]::Create($Upstream)
    $req.Method           = "POST"
    $req.ContentType      = "application/json"
    $req.UserAgent        = "car-ai-proxy/1.0"
    $req.Timeout          = 25000
    $req.ReadWriteTimeout = 25000
    if ($auth) { $req.Headers.Add("Authorization", $auth) }

    $bytes = [Text.Encoding]::UTF8.GetBytes($body)
    $req.ContentLength = $bytes.Length

    $st = $req.GetRequestStream()
    $st.Write($bytes, 0, $bytes.Length)
    $st.Close()

    try {
        $r = $req.GetResponse()
        $rd = New-Object IO.StreamReader($r.GetResponseStream(), [Text.Encoding]::UTF8)
        $txt = $rd.ReadToEnd()
        $rd.Close(); $r.Close()
        return $txt
    } catch [Net.WebException] {
        # 上游 4xx/5xx 时，错误 JSON 在异常里，把它抠出来回给板子，
        # 这样板子界面上显示的是"余额不足""key 不对"这种真话，而不是干巴巴的状态码。
        $e = $_.Exception
        if ($e.Response -ne $null) {
            $rd = New-Object IO.StreamReader($e.Response.GetResponseStream(), [Text.Encoding]::UTF8)
            $txt = $rd.ReadToEnd()
            $rd.Close(); $e.Response.Close()
            return $txt
        }
        throw
    }
}

# ---------- 启动 ----------

$listener = New-Object Net.HttpListener
$scope = "全接口（板子能连）"
$listener.Prefixes.Add("http://+:$Port/")

try {
    $listener.Start()
} catch {
    # 全接口绑定要管理员权限（或者先加 urlacl）。
    # 降级到 localhost 让脚本先跑起来自测，只是板子连不进来。
    # 注意：Start 失败后这个 listener 已经不可用了，必须换一个新的对象。
    $listener = New-Object Net.HttpListener
    $listener.Prefixes.Add("http://localhost:$Port/")
    try {
        $listener.Start()
        $scope = "仅本机（localhost，板子连不进来）"
        Write-Host ""
        Write-Host "没能开放到局域网。要让板子连，管理员 PowerShell 里执行一次：" -ForegroundColor Yellow
        Write-Host "  netsh http add urlacl url=http://+:$Port/ user=Everyone" -ForegroundColor Yellow
        Write-Host "然后重新运行本脚本。" -ForegroundColor Yellow
    } catch {
        Write-Host ""
        Write-Host "监听 $Port 端口失败，端口被占了？换个端口：.\tools\ai_proxy.ps1 -Port 8081" -ForegroundColor Yellow
        exit 1
    }
}

$mode = if ($Mock) { "本地模拟回答" } else { "转发到 $Upstream" }
Write-Log "代理已启动，$scope  模式：$mode"
if (-not $Mock -and -not $Key) {
    Write-Log "警告：没给 API key（-Key 或环境变量 AI_API_KEY），上游大概率会拒绝"
}

# 挑一个"板子真的连得上"的地址。
# 两个坑都要躲：
#   1. 直接取第一个 IPv4 会撞上 VMware/VirtualBox 的虚拟网卡（比如 192.168.160.1），
#      那是宿主机和虚拟机之间的内部网络，板子根本路由不过去。
#   2. 网线没插的网卡照样有 IP（手动配的），但它 Status=Disconnected，
#      连上去只会超时。
# 所以：先按网卡名排除虚拟/蓝牙，再按 Status=Up 只留真正通着的。
$virtPattern = 'VMware|VirtualBox|Hyper-V|vEthernet|Loopback|TAP|TUN|Bluetooth|蓝牙|Npcap|WAN Miniport'

$upAlias = (Get-NetAdapter | Where-Object { $_.Status -eq 'Up' -and $_.InterfaceAlias -notmatch $virtPattern }).InterfaceAlias

$all = Get-NetIPAddress -AddressFamily IPv4 |
       Where-Object { $_.IPAddress -notlike "127.*" -and $_.PrefixOrigin -ne "WellKnown" }

$phys = $all | Where-Object { $upAlias -contains $_.InterfaceAlias }
if (-not $phys) {
    # 全都判成 Down 时退回不判状态，总比什么都不给强
    $phys = $all | Where-Object { $_.InterfaceAlias -notmatch $virtPattern }
}

$myIp = ($phys | Select-Object -First 1).IPAddress

if ($scope -like "全接口*") {
    if ($myIp) {
        Write-Log "板子上这样启动：AI_HOST=$myIp AI_PORT=$Port ./demo <聊天服务器IP> 8888"
        $others = $phys | Select-Object -Skip 1
        if ($others) {
            $list = ($others | ForEach-Object { "$($_.IPAddress)（$($_.InterfaceAlias)）" }) -join "、"
            Write-Log "如果板子不在同一个网段，上面这个 IP 换成：$list"
        }
    } else {
        Write-Log "没找到在用的物理网卡地址，板子那边用 ipconfig 看以太网/WLAN 的 IPv4"
    }
}
Write-Log "按 Ctrl+C 停止"

if ($scope -like "全接口*") {
    # urlacl 只管 HTTP.sys 的绑定权限，Windows 防火墙是另一道门。
    # WiFi 环境下 WLAN 常被判成"专用/公用"网络，公用配置默认直接 Block 入站，
    # 表现就是板子连过来一直超时。这条规则加一次就够，对所有配置文件生效。
    Write-Log "板子连不上（超时）先加防火墙放行，管理员 PowerShell 执行一次："
    Write-Log "  netsh advfirewall firewall add rule name=car-ai-proxy-$Port dir=in action=allow protocol=TCP localport=$Port"
}

$auth = if ($Key) { "Bearer $Key" } else { "" }
$count = 0

try {
    while ($listener.IsListening) {
        $ctx = $listener.GetContext()
        $req = $ctx.Request
        $resp = $ctx.Response
        $count++
        $sw = [Diagnostics.Stopwatch]::StartNew()

        try {
            $rd = New-Object IO.StreamReader($req.InputStream, [Text.Encoding]::UTF8)
            $body = $rd.ReadToEnd()
            $rd.Close()

            Write-Log ("#{0} {1} {2}  {3} 字节" -f $count, $req.HttpMethod, $req.RawUrl, $body.Length)
            if ($body.Length -gt 0) { Write-Host ("  收: " + $body) -ForegroundColor DarkGray }

            if ($Mock) {
                $q = Get-LastQuestion $body
                $json = New-MockReply $q
            } else {
                $json = Invoke-Upstream $body $auth
            }

            $sw.Stop()
            Write-Log ("  回: {0} 字节，{1} ms" -f $json.Length, $sw.ElapsedMilliseconds)
            Write-Host ("  发: " + $json) -ForegroundColor DarkGray

            Send-Json $resp $json 200
        } catch {
            $sw.Stop()
            Write-Log ("  出错: " + $_.Exception.Message) 
            $err = @{ error = @{ message = $_.Exception.Message } } | ConvertTo-Json -Depth 5 -Compress
            try { Send-Json $resp $err 200 } catch { }
        }
    }
} finally {
    $listener.Stop()
    $listener.Close()
    Write-Log "代理已停止，共处理 $count 个请求"
}