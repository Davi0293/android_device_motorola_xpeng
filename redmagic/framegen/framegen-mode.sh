#!/system/bin/sh
# What the player chose for the game that runs, for our frame generation service. init runs this (init.xpeng.redmagic.rc) as "shell":
#   framegen-mode.sh           after a change and every few seconds
#   framegen-mode.sh cap N     limits the game to N fps; "off" takes the limit away
#   framegen-mode.sh restart   RedMagic wants a session without generated pictures: only upscaling, or the panel's 60 and 90 Hz
# RedMagic's session library stops passing pictures on in such a session (the game freezes) when there is nothing to upscale either, and
# a running session does not learn a new number reliably. So it always starts with "one generated picture per real one"
# (vendor.gpp.gfrc.interp.rate), and our service decides whether to make any.
game_mode=$(settings get global game_gfrc_mode)     # package+XYZ,...: X upscaling, Y generated per real one, Z on; the running game is first
first=${game_mode%%,*}; game=${first%+*}; xyz=${first##*+}

case "$game" in ''|null|*[!A-Za-z0-9._]*) exit 0 ;; esac

if [ "$1" = cap ]; then
    # The call RedMagic makes for its own limits, for this game only: fpsControl(package, 4000 = limit, fps or 0), then (package, 10000, 0).
    # Not "dumpsys SurfaceFlinger --fpsControl_Limit_off": that turns RedMagic's limits off too, until the next start
    fps=$2; [ "$fps" = off ] && fps=0
    case "$fps" in ''|*[!0-9]*) exit 0 ;; esac
    service call ZteSurfaceFlingerExt 2 s16 "$game" i32 4000 i32 "$fps"
    service call ZteSurfaceFlingerExt 2 s16 "$game" i32 10000 i32 0
    exit 0
fi

chosen() {                                          # the number for this game in a list "package+30,package+60", or 0
    list=",$(settings get global "$1"),"
    case "$list" in *",$game+"*) n=${list#*",$game+"}; n=${n%%,*} ;; *) n=0 ;; esac
    case "$n" in ''|*[!0-9]*) n=0 ;; esac
    echo "$n"
}
fps=$(chosen framegen_fps)                          # how fast the game runs
hz=$(chosen framegen_hz)                            # the screen's rate in the 60 and 90 Hz modes
only=0; case "$xyz" in ?0?) [ "$hz" = 0 ] && only=1 ;; esac
setprop debug.framegen.fps "$fps"
setprop debug.framegen.hz "$hz"
setprop debug.framegen.only "$only"                 # only upscaling

[ "$1" = restart ] || exit 0
sleep 0.3                                           # the old session needs a moment to end
case "$xyz" in 00?|??0) exit 0 ;; ???) ;; *) exit 0 ;; esac
[ "$(settings get global game_gfrc_mode)" = "$game_mode" ] || exit 0
# RedMagic switches the session on before it sets the number, so this also runs when High or Ultra start: keep their number
number=${xyz#?}; number=${number%?}; [ "$number" = 0 ] && number=1
setprop vendor.gpp.gfrc.interp.rate "$number"
setprop vendor.gpp.frc.enable 0x22
