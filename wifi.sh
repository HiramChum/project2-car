#!/bin/sh
#
# wifi.sh —— 车机界面上那个 WiFi 开关背后真正干活的脚本
#
# 用法（界面会自己调，不用手敲）：
#   sh wifi.sh on    连热点 + 拿 DHCP
#   sh wifi.sh off   断开关网卡
#
# 部署：必须放到 /userdata/wifi.sh（数据分区，重刷 rootfs 不会丢）
#   scp wifi.sh root@<板子IP>:/userdata/
#   sed -i 's/\r$//' /userdata/wifi.sh      # Windows 编辑过会带 CRLF，必须去掉
# 不用 chmod +x —— car_ui.c 是用 "sh <脚本>" 调的，只读就能跑。
#
# car_ui.c 的查找顺序：/userdata/wifi.sh -> /usr/bin/wifi.sh -> ./wifi.sh
# 板上根目录那个 /wifi.sh 是学校热点用的旧脚本，别让它抢先生效，
# 所以这份一定要落到 /userdata/。
#
# 手动调试：
#   sh /userdata/wifi.sh on
#   wpa_cli -i wlan0 status            # wpa_state=COMPLETED 才算真连上
#   ip -4 addr show wlan0

IFACE=wlan0
CONF=/tmp/wpa_car.conf          # 不碰系统原有的 wpa_supplicant.conf
LOG=/tmp/wpa_car.log            # supplicant 自己的日志，连不上时看这里

# ================= 热点信息，换网络只改这两行 =================
# 注意：扫描结果里这个热点叫 "LAPTOP-9RQOFU9V 0822"，中间有空格、
# 结尾还有 0822，少一个字符都连不上。单引号包住，空格原样保留。
SSID='LAPTOP-9RQOFU9V 0822'

# 密码候选，用 | 分隔。写进同一个配置文件里的多个 network 段，
# wpa_supplicant 会按顺序自己试，不用起停四次。
# Windows 移动热点默认生成的密码形如 B93s<275，所以把它放第一个。
PSK_LIST='B93s<275'
# =============================================================

say() { echo "[wifi] $*"; }

need() {
    command -v "$1" >/dev/null 2>&1
}

# 当前认证状态：有 wpa_cli 就问它；问不到（ctrl_interface 目录不存在）
# 就退回读 sysfs 的 operstate
wpa_state() {
    st=""

    if need wpa_cli; then
        st=$(wpa_cli -i "$IFACE" status 2>/dev/null | sed -n 's/^wpa_state=//p')
    fi

    if [ -n "$st" ]; then
        echo "$st"
        return
    fi

    case "$(cat /sys/class/net/$IFACE/operstate 2>/dev/null)" in
        up)      echo COMPLETED ;;
        dormant) echo SCANNING ;;
        *)       echo DISCONNECTED ;;
    esac
}

# 一个 SSID 配多个 network 段，密码不同，supplicant 依次试
write_conf() {
    OLD_IFS=$IFS
    IFS='|'
    set -- $PSK_LIST
    IFS=$OLD_IFS

    {
        echo 'ctrl_interface=/var/run/wpa_supplicant'
        echo 'update_config=1'
        echo 'country=CN'

        for p in "$@"; do
            printf '\nnetwork={\n    ssid="%s"\n    psk="%s"\n    key_mgmt=WPA-PSK\n    pairwise=CCMP TKIP\n    group=CCMP TKIP\n    scan_ssid=1\n}\n' \
                   "$SSID" "$p"
        done
    } > "$CONF"
}

# 解 rfkill 封锁。注意这块板子的 state 值不可信：实测 rfkill0 是
# soft=1 却 state=0，rfkill1 是 soft=0 却 state=1，两者正好相反。
# 所以判定只认 hard / soft 两个原始值，不拿 state 当依据。
rfkill_unblock() {
    rfkill unblock all >/dev/null 2>&1

    for d in /sys/class/rfkill/rfkill*; do
        [ -d "$d" ] || continue
        echo 0 > "$d/soft" >/dev/null 2>&1
    done

    sleep 1

    # 只有 hard=1 才是真硬封锁（GPIO 或模组电源脚拉低），软件解不开
    for d in /sys/class/rfkill/rfkill*; do
        [ -e "$d/hard" ] || continue
        if [ "$(cat "$d/hard" 2>/dev/null)" = "1" ]; then
            say "警告：$(basename "$d") 硬封锁中（hard=1），软件解不开"
            return 1
        fi
    done

    return 0
}

# 网卡的管理态（IFF_UP）是不是拉起来了。
#
# 这里绝对不能用 operstate / ip link 的 "state UP" 当判定标准，那是个
# 自相矛盾的判据：无线网卡在"没关联 AP"的时候 state 天然就是 DOWN，
# 而"没关联"恰恰是我们要去连的起点。拿它当"拉起成功"的标准，就变成
# "必须先连上才能算网卡起来了"，于是每次断开之后再开，wlan_up 都判失败，
# do_on 直接报"网卡起不来"，界面那个开关就永远连不回去，只能进命令行救。
#
# 正确判据是管理态 IFF_UP：它跟有没有关联、有没有 carrier 完全无关，
# 这才是"网卡本身开没开"的意思。
admin_up() {
    # 看 ip link 第一行尖括号里的 UP 标志（就是 IFF_UP），而不是行尾那个 state。
    # 无线网卡没关联 AP 的时候 state 天然是 DOWN，但尖括号里的 UP 照样在，
    # 这才是"网卡本身开着"的意思。
    ip link show "$IFACE" 2>/dev/null | head -1 | grep -q '<[^>]*UP'
}

# 把网卡拉起来。ip link set up 会"成功返回"但驱动可能拒绝（模组掉电），
# 所以要验证 IFF_UP 真的置上了才认成功。
wlan_up() {
    sleep 1
    UP_ERR=""

    n=0
    while [ $n -lt 8 ]; do
        UP_ERR=$(ip link set "$IFACE" up 2>&1 >/dev/null)
        if admin_up; then
            UP_ERR=""
            return 0
        fi
        ifconfig "$IFACE" up >/dev/null 2>&1
        n=$((n + 1))
        sleep 1
    done

    return 1
}

# 用当前 supplicant 真的扫一次，看能不能扫到热点。
# 只看 wpa_cli status 有没有返回是不够的：SCANNING 状态也会返回
# address/uuid，但那种情况下扫不到任何 AP，永远关联不上。
supp_scan_ok() {
    SCAN_CNT=0
    wpa_cli -i "$IFACE" scan >/dev/null 2>&1

    n=0
    while [ $n -lt 8 ]; do
        SCAN_CNT=$(wpa_cli -i "$IFACE" scan_results 2>/dev/null | grep -c '^[0-9a-fA-F][0-9a-fA-F]:')
        [ "$SCAN_CNT" -gt 0 ] && return 0
        n=$((n + 1))
        sleep 1
    done

    return 1
}

# 清场：杀掉所有 supplicant，并删掉它留下的控制 socket。
# 这一步是必须的 —— 进程被 kill 后 /var/run/wpa_supplicant/wlan0 这个
# socket 文件还在，下一次启动会报 "ctrl_iface exists and seems to be in
kill_supp() {
    wpa_cli -i "$IFACE" terminate >/dev/null 2>&1
    sleep 1

    # 不能用 pidof wpa_supplicant：板厂的二进制可能叫别的名字
    # （比如 wpa_supplicant_rtw），名字对不上就杀不掉，它继续占着
    # 网卡和 ctrl socket，我们新起的那个就起不来。所以扫 /proc 按
    # 命令行关键字杀，不管它叫什么。
    for pid in $(ls /proc 2>/dev/null); do
        case "$pid" in
            [0-9]*) ;;
            *) continue ;;
        esac
        cmd=$(tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null)
        case "$cmd" in
            *supplicant*) kill "$pid" >/dev/null 2>&1 ;;
        esac
    done

    sleep 1

    for pid in $(ls /proc 2>/dev/null); do
        case "$pid" in
            [0-9]*) ;;
            *) continue ;;
        esac
        cmd=$(tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null)
        case "$cmd" in
            *supplicant*) kill -9 "$pid" >/dev/null 2>&1 ;;
        esac
    done

    rm -f "/var/run/wpa_supplicant/$IFACE" >/dev/null 2>&1
    rm -f "/var/run/wpa_supplicant/$IFACE.ctrl" >/dev/null 2>&1
}

start_supp() {
    # 先让可能已经在跑的 supplicant 让位，不然同一个网卡抢两次会失败
    kill_supp
    mkdir -p /var/run/wpa_supplicant >/dev/null 2>&1

    # nl80211 是主流驱动接口，wext 是老驱动。RTL8723DS 这类老片子
    # 在 nl80211 下能起来但扫不到 AP，必须靠"能不能扫到"来判定，
    # 不能靠 wpa_cli status 有没有返回。
    for drv in nl80211 wext; do
        # 每次起 supplicant 之前都重新把网卡拉起来：
        # 上一次失败时我们可能 down 过它，或者驱动自己把它置成
        # INTERFACE_DISABLED，那种状态下 scan 一律 FAIL。
        rfkill_unblock
        if ! wlan_up; then
            say "网卡 $IFACE 起不来（一直 DOWN），换下一个驱动接口"
            kill_supp
            continue
        fi

        say "启动 supplicant（驱动接口 $drv）..."
        wpa_supplicant -B -D "$drv" -i "$IFACE" -c "$CONF" -f "$LOG" >/dev/null 2>&1
        sleep 2

        if supp_scan_ok; then
            say "驱动接口 $drv 正常，扫到 $SCAN_CNT 个热点"
            return 0
        fi

        st=$(wpa_state)
        say "驱动接口 $drv 扫不到热点（状态 $st），换下一个"
        kill_supp
    done

    say "两个驱动接口都扫不到热点，看 $LOG"
    return 1
}

# 关掉无线网卡的省电模式。RTL8723DS 这类 SDIO 模组默认 power save=on，
# 空闲一会儿芯片就休眠，下一个包要等它醒过来，表现为"点刷新卡好几秒"
# 甚至首包超时。这条不依赖 DHCP，只要网卡在就执行。
# 注意：这个设置重启就失效，所以每次连上都补一刀。
no_power_save() {
    if need iw; then
        iw dev "$IFACE" set power_save off >/dev/null 2>&1

        if [ "$(iw dev "$IFACE" get power_save 2>/dev/null | awk '{print $NF}')" = "on" ]; then
            say "省电模式没关掉（驱动不支持），不影响演示，只是首包可能慢一点"
        else
            say "省电模式已关闭"
        fi
    elif need iwconfig; then
        iwconfig "$IFACE" power off >/dev/null 2>&1
        say "已用 iwconfig 关闭省电模式"
    fi

    return 0
}

# 板上是 dhcpcd 体系（学校那份脚本用的就是它），优先走 dhcpcd，
# 没有才退 udhcpc / dhclient。几个客户端抢同一张网卡会互相踩。
get_ip() {
    if need dhcpcd; then
        if pidof dhcpcd >/dev/null 2>&1; then
            dhcpcd -n "$IFACE" >/dev/null 2>&1
        else
            dhcpcd "$IFACE" >/dev/null 2>&1
        fi
    elif need udhcpc; then
        udhcpc -i "$IFACE" -q -n -t 6 -T 2 >/dev/null 2>&1
    elif need dhclient; then
        dhclient -4 "$IFACE" >/dev/null 2>&1
    fi

    n=0
    while [ $n -lt 12 ]; do
        if ip -4 addr show "$IFACE" 2>/dev/null | grep -q 'inet '; then
            no_power_save
            return 0
        fi
        n=$((n + 1))
        sleep 1
    done

    return 1
}

# 板上是否已有 supplicant 在跑（板厂开机自启的那个）
supp_alive() {
    wpa_cli -i "$IFACE" status 2>/dev/null | grep -q '^wpa_state='
}

# 删掉网络表里 SSID 和我们完全一样的旧条目，避免每跑一次脚本就往
# 表里堆一批重复的 network
del_our_nets() {
    wpa_cli -i "$IFACE" list_networks 2>/dev/null | grep -F "$SSID" | awk '{print $1}' | while read -r id; do
        case "$id" in
            [0-9]*) wpa_cli -i "$IFACE" remove_network "$id" >/dev/null 2>&1 ;;
        esac
    done
}

# 往已运行的 supplicant 里直接加网络。这条路实测可用：板厂那个
# supplicant 能扫描能关联，我们只是让它多认一个网络，不用起停进程。
add_nets_via_cli() {
    del_our_nets

    OLD_IFS=$IFS
    IFS='|'
    set -- $PSK_LIST
    IFS=$OLD_IFS

    first=""
    for p in "$@"; do
        id=$(wpa_cli -i "$IFACE" add_network 2>/dev/null | tail -1)
        case "$id" in
            [0-9]*) ;;
            *) return 1 ;;
        esac

        wpa_cli -i "$IFACE" set_network "$id" ssid "\"$SSID\"" >/dev/null 2>&1
        wpa_cli -i "$IFACE" set_network "$id" psk "\"$p\"" >/dev/null 2>&1
        wpa_cli -i "$IFACE" set_network "$id" key_mgmt WPA-PSK >/dev/null 2>&1
        wpa_cli -i "$IFACE" set_network "$id" scan_ssid 1 >/dev/null 2>&1
        wpa_cli -i "$IFACE" enable_network "$id" >/dev/null 2>&1
        [ -z "$first" ] && first=$id
    done

    [ -n "$first" ] || return 1
    wpa_cli -i "$IFACE" select_network "$first" >/dev/null 2>&1
    return 0
}

# 等认证完成，最长 25 秒（多个密码候选要逐个试）
wait_completed() {
    n=0
    while [ $n -lt 25 ]; do
        [ "$(wpa_state)" = "COMPLETED" ] && return 0
        n=$((n + 1))
        sleep 1
    done
    return 1
}
do_on() {
    if ! need wpa_supplicant; then
        say "板上没有 wpa_supplicant，先把 wifi 工具装上再来"
        return 2
    fi

    [ -e "/sys/class/net/$IFACE" ] || { say "没有 $IFACE 这张网卡"; return 3; }

    # 有些镜像默认把无线 rfkill 掉，先放开；没有 rfkill 命令就走 sysfs
    if ! rfkill_unblock; then
        say "rfkill 解不开（硬封锁），这种软件救不了，只能重启或查 GPIO/WL_REG_ON"
        return 7
    fi

    if ! wlan_up; then
        say "网卡 $IFACE 起不来：${UP_ERR:-无报错但 IFF_UP 没置上}"
        say "带 RF-kill 字样 = 还没解禁；无报错但 IFF_UP 还是 0 = 模组掉电，reboot 一次最稳"
        return 6
    fi

    say "目标 SSID=[$SSID]，密码候选：$(echo "$PSK_LIST" | tr '|' ' ')"

    # 板上本来就有 supplicant 在跑（板厂开机自启的那个），它能扫描、
    # 能关联。直接往它里面加网络是最省事也最稳的路，实测可用。
    if supp_alive; then
        say "检测到已有 supplicant，直接往里加网络"
        if add_nets_via_cli && wait_completed; then
            say "认证通过"
            if ! get_ip; then
                say "认证过了但没拿到 IP，手动补一刀：dhcpcd -n $IFACE"
                return 4
            fi
            ip -4 addr show "$IFACE" 2>/dev/null | sed -n 's/^/    /p'
            say "完成"
            return 0
        fi
        say "复用已有 supplicant 失败（状态 $(wpa_state)），改为自己起一个"
    fi

    # 兜底：自己起 supplicant，用 /tmp/wpa_car.conf
    write_conf
    if ! start_supp; then
        say "supplicant 起不来，先解决这个再谈密码"
        return 5
    fi

    if ! wait_completed; then
        say "没连上（状态 $(wpa_state)）"
        say "检查：SSID 是否完全一致 / 密码对不对 / 笔记本热点是否还开着"
        say "supplicant 认到的网络（这里为空 = 配置文件根本没被读进去）："
        wpa_cli -i "$IFACE" list_networks 2>/dev/null | sed -n 's/^/    /p'
        say "此刻扫到的 laptop 热点："
        wpa_cli -i "$IFACE" scan_results 2>/dev/null | grep -i laptop | sed -n 's/^/    /p'
        say "supplicant 日志尾部："
        tail -n 12 "$LOG" 2>/dev/null | sed -n 's/^/    /p'
        wpa_cli -i "$IFACE" status 2>/dev/null | sed -n 's/^/    /p'
        return 1
    fi

    say "认证通过"

    if ! get_ip; then
        say "认证过了但没拿到 IP，手动补一刀：dhcpcd -n $IFACE"
        return 4
    fi

    ip -4 addr show "$IFACE" 2>/dev/null | sed -n 's/^/    /p'
    say "完成"
    return 0
}

do_off() {
    if [ "$(wpa_state)" = "COMPLETED" ]; then
        wpa_cli -i "$IFACE" disconnect >/dev/null 2>&1
    fi

    # 故意不杀 supplicant：杀掉板厂那个进程后它不一定被守护拉回来，
    # 下次 on 就只能靠自己起一个，风险更大。只断开、清地址就够了，
    # 下次 on 直接复用同一个 supplicant，最稳。

    ip addr flush dev "$IFACE" >/dev/null 2>&1
    # 故意不 down 网卡：RTL8723DS 这类 SDIO 模组一旦被 down 掉，
    # 再 ip link set up 会"成功返回"但 state 永远停在 DOWN，
    # 只能重启板子才能恢复。保持 UP 只断开连接，下次 on 才连得上。
    #
    # 补这一刀的原因：断开后无线网卡没 carrier，operstate 会显示 down，
    # 但那只是"没连上"，不代表 IFF_UP 掉了。这里显式 set up 一次，
    # 保证管理态一直是 UP，下次点开关时 wlan_up 一次就能过。
    ip link set "$IFACE" up >/dev/null 2>&1

    say "已关闭"
    return 0
}

case "$1" in
    on)  do_on ;;
    off) do_off ;;
    *)   echo "用法: sh $0 on|off" ; exit 64 ;;
esac