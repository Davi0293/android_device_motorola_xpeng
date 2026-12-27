#!/system/bin/sh
# What the player chose for the game that runs, for our frame generation service. init runs this (init.xpeng.redmagic.rc) as "shell":
#   framegen-mode.sh           after a change and periodically
#   framegen-mode.sh cap N     limits the game to N fps; "off" takes the limit away
#   framegen-mode.sh restart   RedMagic wants a session without generated pictures: only upscaling, or the panel's 60 and 90 Hz
# RedMagic's session library stops passing pictures on in such a session (the game freezes) when there is nothing to upscale either, and
# a running session does not learn a new number reliably. So it always starts with "one generated picture per real one"
# (vendor.gpp.gfrc.interp.rate), and our service decides whether to make any.

if [ "$1" = cap ]; then
    # Format: "fps[,package[,nonce]]" (or legacy "off"/"60").
    # Passing package+nonce inside vendor.xpeng.framegen.cap lets init deliver it to shell without
    # vendor_default_prop SELinux denials, guarantees init triggers on repeated "off", and skips settings dump.
    arg=$2
    fps=${arg%%,*}
    rest=${arg#"$fps"}
    game=""
    if [ "${rest#,}" != "$rest" ]; then
        rest=${rest#,}
        game=${rest%%,*}
    fi
    [ -z "$game" ] && game=$(getprop debug.framegen.pkg)
    [ -z "$game" ] && game=$(settings get global red_magic_forground_pkg 2>/dev/null)
    case "$game" in ''|null|*[!A-Za-z0-9._]*) exit 0 ;; esac
    setprop debug.framegen.pkg "$game"
    [ "$fps" = off ] && fps=0
    case "$fps" in ''|*[!0-9]*) exit 0 ;; esac
    if [ "$fps" = 0 ]; then
        # ZteSfExtLib skips sending TransactionCompletedListener::onNotifyMsg(4000, -1) if SF already
        # thinks the limit is -1, leaving a stale app-side FpsControlConfig stuck at 30/60 fps.
        # Poking a non-limiting 144 first forces SF to push -1 to the game process cleanly.
        service call ZteSurfaceFlingerExt 2 s16 "$game" i32 4000 i32 144 >/dev/null 2>&1
        service call ZteSurfaceFlingerExt 2 s16 "$game" i32 10000 i32 0 >/dev/null 2>&1
        sleep 0.1
    fi
    service call ZteSurfaceFlingerExt 2 s16 "$game" i32 4000 i32 "$fps" >/dev/null 2>&1
    service call ZteSurfaceFlingerExt 2 s16 "$game" i32 10000 i32 0 >/dev/null 2>&1
    exit 0
fi

# Single settings dump (~120ms) instead of 4-5 separate JVM launches (~650ms CPU spikes while gaming).
dump=$(settings list global 2>/dev/null)
get_key() {
    printf '%s\n' "$dump" | sed -n "s/^$1=//p" | head -n 1
}

game_mode=$(get_key game_gfrc_mode)                 # package+XYZ,...: X upscaling, Y generated per real one, Z on
active=$(getprop debug.framegen.pkg)
[ -z "$active" ] && active=$(get_key red_magic_forground_pkg)

game=""
xyz=""
if [ -n "$active" ]; then
    case ",$game_mode," in
        *",$active+"*)
            game="$active"
            rest=${game_mode#*"$active+"}
            xyz=${rest%%,*}
            ;;
    esac
fi
if [ -z "$game" ]; then
    first=${game_mode%%,*}
    game=${first%+*}
    xyz=${first##*+}
fi

case "$game" in ''|null|*[!A-Za-z0-9._]*) exit 0 ;; esac

chosen() {                                          # the number for this game in a list "package+30,package+60", or 0
    list=",$(get_key "$1"),"
    case "$list" in *",$game+"*) n=${list#*",$game+"}; n=${n%%,*} ;; *) n=0 ;; esac
    case "$n" in ''|*[!0-9]*) n=0 ;; esac
    echo "$n"
}
fps=$(chosen framegen_fps)                          # how fast the game runs
hz=$(chosen framegen_hz)                            # the screen's rate in the 60 and 90 Hz modes
only=0; case "$xyz" in ?0?) [ "$hz" = 0 ] && only=1 ;; esac
up=1.0
case "$xyz" in
    1??) up=1.5 ;;
    2??) up=2.0 ;;
esac
setprop debug.framegen.fps "$fps"
setprop debug.framegen.hz "$hz"
setprop debug.framegen.only "$only"                 # only upscaling
setprop debug.framegen.upscale "$up"                # SGSR1 upscale factor (1.0 / 1.5 / 2.0)
sharp=$(chosen framegen_sharp)
[ "$sharp" != 0 ] && setprop debug.framegen.sharp "$sharp"

[ "$1" = restart ] || exit 0
sleep 0.3                                           # the old session needs a moment to end
case "$xyz" in 00?|??0) exit 0 ;; ???) ;; *) exit 0 ;; esac
[ "$(settings get global game_gfrc_mode)" = "$game_mode" ] || exit 0
# RedMagic switches the session on before it sets the number, so this also runs when High or Ultra start: keep their number
number=${xyz#?}; number=${number%?}; [ "$number" = 0 ] && number=1
setprop vendor.gpp.gfrc.interp.rate "$number"
setprop vendor.gpp.frc.enable 0x22
