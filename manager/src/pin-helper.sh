# SPDX-License-Identifier: GPL-3.0-or-later
# Starts a pinned program in the Linux desktop that is on the screen. The manager sends this text in with every call (pins.c); it runs as root,
# outside of any login:  /bin/sh -c TEXT inneros-pin wait|start|watch KIND APP NAME TAG [SEEN]
# It writes no file, and unlocks nothing: a program behind a locked screen is there after the user has unlocked it.
#   wait   0: a user's desktop is on the screen and ready   10: not yet (after 15 s at the latest)
#   start  0: started   3: this user doesn't have the program   4: the desktop is gone again   5: it couldn't be started
#          6: Steam was asked to start it and hasn't yet (it may want a login first)   10: Steam isn't ready for that yet (after 15 s; SEEN is 1 from then on)
#   watch  10: the program runs (SEEN is 0)   11: it has quit (SEEN is 1)   12: nothing new (after 20 s)   13: the desktop was closed, too
exec </dev/null >/dev/null 2>&1
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C
mode=$1 kind=$2 app=$3 name=$4 tag=$5 seen=$6
id=${app%.desktop}
nl='
'
systemd() { [ -d /run/systemd/system ]; }
field() { printf '%s\n' "$1" | sed -n "s/^$2=//p" | sed -n 1p; }

# ---- whose desktop is on the screen: $uid $user $gid $home $shell $run $bus ----
account() {
    entry=$(getent passwd "$uid") || entry=$(grep "^[^:]*:[^:]*:$uid:" /etc/passwd) || return 1
    user=${entry%%:*} rest=${entry#*:*:*:} shell=${entry##*:}
    gid=${rest%%:*} home=${entry%:*} home=${home##*:}
    run=/run/user/$uid bus=unix:path=/run/user/$uid/bus
}
find_session() {
    if command -v loginctl; then                                # systemd's, or elogind's
        sid=$(loginctl show-seat seat0 -p ActiveSession | sed -n 's/^ActiveSession=//p')
        [ -n "$sid" ] || return 1
        seat=$(loginctl show-session "$sid" -p User -p Class -p Type -p State -p TimestampMonotonic) || return 1
        case $(field "$seat" Class) in user|user-early|user-light) ;; *) return 1 ;; esac      # not the login screen
        case $(field "$seat" Type) in wayland|x11|mir) ;; *) return 1 ;; esac
        [ "$(field "$seat" State)" = active ] || return 1
        uid=$(field "$seat" User)
    else                                                        # no login manager: who draws on the screen
        systemd && return 1
        uid=
        for fd in /proc/[0-9]*/fd/*; do
            case $(readlink "$fd") in /dev/dri/card*) ;; *) continue ;; esac
            owner=$(stat -c %u "${fd%/fd/*}") && [ "$owner" -ge 1000 ] && [ "$owner" -lt 60000 ] && uid=$owner && break
        done
    fi
    [ -n "$uid" ] && [ "$uid" -gt 0 ] && account
}
# A session older than this has told its service manager all it is going to.
settled() {
    began=$(field "$seat" TimestampMonotonic) up=$(cat /proc/uptime) up=${up%%.*}
    [ -z "$began" ] || [ $((up - began / 1000000)) -ge 45 ]
}

as_user() {
    set -- env -i "HOME=$home" "USER=$user" "LOGNAME=$user" "SHELL=${shell:-/bin/sh}" "PATH=/usr/local/bin:/usr/bin:/bin:/usr/local/games:/usr/games" \
        "XDG_RUNTIME_DIR=$run" "DBUS_SESSION_BUS_ADDRESS=$bus" "$@"
    if setpriv --reuid "$uid" --regid "$gid" --init-groups true; then setpriv --reuid "$uid" --regid "$gid" --init-groups "$@"
    elif command -v runuser; then runuser -u "$user" -- "$@"
    else su -s /bin/sh "$user" -c 'exec "$@"' sh "$@"; fi
}

# ---- its display ----
shown() {                                                       # is the display that these variables name there?
    wayland=$(field "$1" WAYLAND_DISPLAY) x=$(field "$1" DISPLAY)
    case $wayland in '') ;; /*) [ -S "$wayland" ] && return ;; *) [ -S "$run/$wayland" ] && return ;; esac
    case $x in :*) x=${x#:}; [ -S "/tmp/.X11-unix/X${x%%.*}" ] && return ;; esac
    return 1
}
environment() { tr '\0' '\n' < "/proc/$1/environ"; }
# A desktop that doesn't tell the service manager about its display (plain Sway): the display most of the user's programs are on, and the oldest of them.
# Programs in a sandbox and those on a nested display have others.
borrow() {
    root=$(readlink /proc/1/ns/mnt)
    program=$(for p in $(find /proc -maxdepth 1 -name '[0-9]*' -uid "$uid"); do
        [ "$(readlink "$p/ns/mnt")" = "$root" ] || continue
        vars=$(environment "${p#/proc/}") || continue
        systemd || { dir=$(field "$vars" XDG_RUNTIME_DIR); run=${dir:-$run}; }
        shown "$vars" && echo "$(field "$vars" WAYLAND_DISPLAY)|$(field "$vars" DISPLAY) ${p#/proc/}"
    done | awk '{ n[$1]++; if (!($1 in old) || $2 < old[$1]) old[$1] = $2 }
                END { for (d in n) if (n[d] > most || (n[d] == most && old[d] < pid)) { most = n[d]; pid = old[d] } if (most) print pid }')
    [ -n "$program" ] || return 1
    vars=$(environment "$program")
    borrowed=$(printf '%s\n' "$vars" | grep -E '^(WAYLAND_DISPLAY|DISPLAY|XAUTHORITY|XDG_(CURRENT_DESKTOP|SESSION_TYPE|SESSION_DESKTOP|DATA_DIRS|CONFIG_DIRS)|DESKTOP_SESSION|LANG|LC_[A-Z]+|(GTK|QT|SDL)_IM_MODULE|XMODIFIERS)=')
    systemd && return
    dir=$(field "$vars" XDG_RUNTIME_DIR) run=${dir:-$run}
    dir=$(field "$vars" DBUS_SESSION_BUS_ADDRESS) bus=${dir:-$bus}
}
ready() {
    borrowed=
    find_session || return 1
    if ! systemd; then settled && borrow; return; fi
    vars=$(as_user systemctl --user show-environment) || return 1
    shown "$vars" || { settled && borrow; } || return 1
    as_user systemctl --user -q is-active graphical-session.target || settled
}

# ---- the program ----
desktop_file() {
    for dir in "$home/.local/share" "$home/.local/share/flatpak/exports/share" /var/lib/flatpak/exports/share /usr/local/share /usr/share /var/lib/snapd/desktop; do
        [ -f "$dir/applications/$app" ] && file=$dir/applications/$app && return
    done
    return 1
}
command_of() { sed -n '/^\[Desktop Entry\]/,/^\[[^D]/s/^Exec[[:space:]]*=[[:space:]]*//p' "$file" | sed 1q; }
# A game that Steam put on the desktop or into the menu is started like any other of its games: its file only hands Steam the address.
shortcut() {
    [ "$kind" = desktop ] && desktop_file || return
    command=$(command_of)
    game=$(printf %s "$command" | sed -n 's|.*steam://rungameid/\([0-9][0-9]*\).*|\1|p')
    [ -n "$game" ] || return
    case $command in *com.valvesoftware.Steam*) kind=steam-flatpak ;; *) kind=steam ;; esac
    app=$game
}

# ---- start ----
steam_has() {                                                   # is the game in one of the libraries of this Steam folder?
    [ -f "$1/steamapps/appmanifest_$app.acf" ] && return
    [ -n "$(sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$1/steamapps/libraryfolders.vdf" |
        while IFS= read -r library; do [ -f "$library/steamapps/appmanifest_$app.acf" ] && echo yes; done)" ]
}
# What ends up in a unit's command line: systemd replaces variables there.
literal() { if systemd; then printf '%s' "$1" | sed 's/\$/$$/g'; else printf '%s' "$1"; fi; }
# GNOME opens its overview after a login and leaves it open behind a program that nobody clicked there.
overview() {
    set -- org.gnome.Shell /org/gnome/Shell org.gnome.Shell OverviewActive
    for _ in 1 2 3 4 5 6; do
        case $(as_user busctl --user --auto-start=no --timeout=3 get-property "$@") in
        'b true') as_user busctl --user --auto-start=no --timeout=3 set-property "$@" b false ;;
        'b false') ;;
        *) return ;;                                            # not GNOME
        esac
        sleep 0.5
    done
}
# launch INSTANCE COMMAND...
launch() {
    instance=$1
    shift
    IFS=$nl
    set -f
    if systemd; then
        # gio ends as soon as the program runs: the unit has to last as long as anything in it does.
        version=$(systemctl --version | sed -n '1s/^systemd \([0-9]*\).*/\1/p')
        last=ExitType=cgroup
        [ "${version:-0}" -ge 250 ] || last=KillMode=process
        set -- -- "$@"
        for variable in $borrowed; do set -- "--setenv=$variable" "$@"; done
        as_user systemd-run --user --quiet --collect --slice=app.slice "--unit=app-$unit@$instance.service" "--description=$name" --service-type=exec \
            -p "$last" "--working-directory=$home" "$@" || exit 5
    else
        # Into the desktop's own group, so that logging out ends the program, too.
        group=$(sed -n 's/^0:://p' "/proc/$program/cgroup")
        [ -n "$group" ] && echo $$ > "/sys/fs/cgroup$group/cgroup.procs"
        for variable in $borrowed; do set -- "$variable" "$@"; done
        as_user env "INNEROS_PIN=$tag" "$@" &
    fi
    set +f
    unset IFS
}
# The Steam that carries out addresses: $steam $log.  Its updater comes first, has the same name, listens on the same pipe and forgets what it hears when it makes
# way for the real one, which is the one that writes console_log.txt.  $starting: something of Steam runs.
steam_up() {
    starting=
    for steam in $(grep -lsx -e steam -e steam.sh /proc/[0-9]*/comm); do
        steam=${steam%/comm}
        [ "$(stat -c %u "$steam")" = "$uid" ] || continue
        starting=1
        log=$(find "$steam/fd" -lname '*/logs/console_log.txt' | sed 1q)
        [ -n "$log" ] && [ -n "$(find "$steam/fd" -lname '*/.steam/steam.pipe')" ] && return
    done
    return 1
}
# Has it written the address since it started ($size is empty), or since the log had $size bytes?
asked() {
    if [ -n "$size" ]; then tail -c "+$((size + 1))" "$log"; else awk '/Console Log Start/ { text = "" } /rungameid/ { text = text $0 "\n" } END { printf "%s", text }' "$log"; fi |
        grep -qE "steam://rungameid/$app([^0-9]|\$)"
}
# Steam started with the desktop, or by somebody else, may be anywhere between its first script and its window, and starts itself again after an update: the
# address goes to the one that stays.  The game isn't started before Steam runs it or writes that it was asked to.
start_steam() {
    end=0 nothing=0
    while [ "$end" -lt 15 ]; do
        if steam_up; then
            if tr '\0' '\n' < "$steam/cmdline" | grep -qxF "steam://rungameid/$app"; then size=; else size=$(stat -L -c %s "$log"); launch "${tag}s" "$@"; fi
            left=30
            while [ -d "$steam" ]; do
                if alive || asked; then overview; exit 0; fi
                [ "$left" -gt 0 ] || exit 6
                sleep 1
                left=$((left - 1))
            done
        elif [ -n "$starting" ]; then nothing=0
        elif [ "$seen" = 1 ]; then nothing=$((nothing + 1))
        else
            launch "$tag" "$@"
            seen=1
        fi
        sleep 1
        end=$((end + 1))
    done
    [ "$nothing" -lt 10 ] || exit 5
    exit 10
}
start() {
    case $kind in
    desktop)
        desktop_file || exit 3
        if gio help launch; then set -- gio launch "$(literal "$file")"
        elif command -v kioclient; then set -- kioclient exec "$(literal "$file")"
        elif command -v gtk-launch; then set -- gtk-launch "$(literal "$id")"
        else
            case $file in */flatpak/exports/*) set -- flatpak run "$(literal "${id##*/}")" ;; *)
                command=$(command_of | sed 's/%[a-zA-Z]//g')
                [ -n "$command" ] || exit 5
                set -- sh -c "$(literal "exec $command")" ;;
            esac
        fi ;;
    steam)
        PATH=$PATH:/usr/games:/usr/local/games command -v steam || exit 3
        [ -n "$game" ] || steam_has "$home/.local/share/Steam" || steam_has "$home/.steam/debian-installation" || steam_has "$home/.steam/steam" ||
            steam_has "$home/snap/steam/common/.local/share/Steam" || exit 3
        set -- steam "steam://rungameid/$app" ;;
    steam-flatpak)
        [ -n "$game" ] || steam_has "$home/.var/app/com.valvesoftware.Steam/.local/share/Steam" || steam_has "$home/.var/app/com.valvesoftware.Steam/data/Steam" || exit 3
        set -- flatpak run com.valvesoftware.Steam "steam://rungameid/$app" ;;
    *) exit 5 ;;
    esac
    cd "$home" || cd /
    case $kind in steam*) start_steam "$@" ;; esac
    launch "$tag" "$@"
    systemd && overview
    exit 0
}

# ---- does it still run ----
# Desktops, Flatpak, Snap and D-Bus all start programs in a group named after them, whoever asked for it.
alive() {
    # Steam's "reaper SteamLaunch AppId=N -- the game".  A program that the user added to Steam has a longer number in its address, with this one in its upper half.
    case $kind in steam*) grep -lsxz "AppId=$(echo "$app" | awk '{ printf "%.0f", $1 > 4294967295 ? int($1 / 4294967296) : $1 }')" /proc/[0-9]*/cmdline; return ;; esac
    if ! systemd; then grep -lsxz "INNEROS_PIN=$tag" /proc/[0-9]*/environ; return; fi
    snap=$(printf %s "$id" | tr _ .)
    groups=$(find /sys/fs/cgroup/user.slice -type d \( -name '*.service' -o -name '*.scope' \))
    IFS=$nl
    for group in $groups; do
        case ${group##*/} in
        app-"$unit"[-@.]*|app-*-"$unit"[-@.]*|dbus-*-"$unit"@*|snap."$snap"[-.]*) grep -q '^populated 1' "$group/cgroup.events" && return ;;
        esac
    done
    return 1
}
game=
case $mode in
start) ready || exit 4; shortcut ;;
watch) find_session && shortcut ;;
esac
if systemd; then unit=$(systemd-escape -- "$(printf %s "$id" | tr / -)"); fi
case $kind in steam*) unit=steam_app_$app ;; esac

case $mode in
wait)
    end=0
    while [ "$end" -lt 15 ]; do
        ready && exit 0
        sleep 1
        end=$((end + 1))
    done
    exit 10 ;;
start)
    start ;;
watch)
    end=0 gone=0
    while [ "$end" -lt 10 ]; do
        if alive; then
            [ "$seen" = 1 ] || exit 10
            gone=0
        elif [ "$seen" = 1 ]; then
            # Flatpak and Snap move a program to its own group while it starts.
            gone=$((gone + 1))
            if [ "$gone" -ge 2 ]; then
                systemd && [ "$(systemctl is-system-running)" = stopping ] && exit 13
                find_session || exit 13
                exit 11
            fi
        fi
        sleep 2
        end=$((end + 1))
    done
    exit 12 ;;
esac
exit 5
