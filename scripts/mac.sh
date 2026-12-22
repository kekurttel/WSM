#!/usr/bin/env bash
# macOS'u başlatır ve güvenle kapatır.
#
#   scripts/mac.sh start            tam macOS masaüstü, tam ekran (Ctrl+Alt+G: klavye Linux'a)
#   scripts/mac.sh window           aynısı, tam ekran yerine pencerede
#   scripts/mac.sh shortcut         uygulama menüsüne "macOS" kısayolunu ekler
#   scripts/mac.sh full             açık Mac penceresini (yeniden) tam ekran yapar
#   scripts/mac.sh apps [uygulama]  her Mac uygulaması ayrı pencerede (ör. com.apple.Safari)
#   scripts/mac.sh stop             macOS'u düzgün kapatır, sonra WSM servisini durdurur
#   scripts/mac.sh status           ne çalışıyor
#   scripts/mac.sh ui               uygulama kütüphanesini açar
#   scripts/mac.sh install <dosya ya da ad>  DMG/PKG/ZIP kurar; adla da olur: install "Visual Studio Code"
#   scripts/mac.sh files            Mac'in dosyalarını ~/Mac klasöründe gösterir (files off: kaldırır)
#   scripts/mac.sh vnc              macOS ekranını bu bilgisayarda VNC ile açar
#   scripts/mac.sh vnc-lan on|off   telefondan/başka bilgisayardan ŞİFRESİZ VNC (şifreyle: vnc-lan on sifreli)
set -uo pipefail

HERE="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/.." && pwd)"
export WSM_ROOT="${WSM_ROOT:-$HERE}"
unset WAYLAND_DEBUG   # açık kalırsa servis günlüğünü doldurur
API="http://127.0.0.1:${WSM_PORT:-17421}"
QEMU="$WSM_ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"

BIN=''
for d in "$HERE/build/main/bin" "$HERE/build/bin" "$HERE/bin"; do
  [[ -x $d/wsmd ]] && { BIN="$d"; break; }
done
[[ -n $BIN ]] || BIN="$(dirname "$(command -v wsmd 2>/dev/null || echo /yok/wsmd)")"
[[ -x $BIN/wsmd ]] || { echo "wsmd bulunamadı. Önce derle: cmake --build build/main" >&2; exit 1; }

# Uygulama menüsünden açılınca terminal yok: söylenenler bildirim olur.
say() { printf '%s\n' "$*"; [[ -z ${MAC_NOTIFY:-} ]] || notify-send -a macOS -i "$HERE/assets/brand/wsm-256.png" macOS "$*" 2>/dev/null; return 0; }
api() { curl -s -m "${3:-10}" -X "$1" ${4+-d "$4"} "$API$2"; }
service_up() { curl -s -m 2 -o /dev/null "$API/api/health"; }

# Bu WSM klasörünün QEMU'su çalışıyor mu? Başka sanal makinelere bakılmaz.
vm_pid() {
  local pid; pid="$(cat "$WSM_ROOT/runtime/reims-ctl/vms/wsm-default/qemu.pid" 2>/dev/null)" || return 1
  [[ $pid =~ ^[0-9]+$ && "$(readlink "/proc/$pid/exe" 2>/dev/null)" == "$(readlink -f "$QEMU")" ]] && echo "$pid"
}
service_pid() {
  local p
  for p in $(pgrep -u "$UID" -x wsmd); do
    [[ "$(readlink "/proc/$p/exe")" == "$(readlink -f "$BIN/wsmd")"* ]] && echo "$p"
  done
}

start_service() {
  service_up && return 0
  mkdir -p "$WSM_ROOT/logs"
  setsid nohup "$BIN/wsmd" >"$WSM_ROOT/logs/wsmd-console.log" 2>&1 </dev/null &
  for _ in {1..40}; do service_up && return 0; sleep 0.25; done
  say "WSM servisi açılmadı. Ayrıntı: $WSM_ROOT/logs/wsmd-console.log" >&2
  return 1
}

# on = tam masaüstü, off = ayrı pencereler. Mod değişirse macOS'u servis yeniden başlatır.
set_mode() {
  local now; now="$(api GET /api/settings/desktop-mode)"
  [[ $1 == on && $now == *'"gpu_desktop":true'* ]] && return 0
  [[ $1 == off && $now == *'"gpu_desktop":false'* ]] && return 0
  local r; r="$(api POST /api/settings/gpu-desktop 120 "$1")"
  [[ $r == *'"ok":true'* ]] || { say "Mod değiştirilemedi: $r" >&2; return 1; }
}

boot() {
  vm_pid >/dev/null || say "macOS açılıyor..."
  local r; r="$(api POST /api/vm/start 120)"
  [[ $r == *'"ok":true'* ]] || { say "macOS açılamadı: $r" >&2; return 1; }
  for _ in {1..60}; do
    [[ "$(api GET /api/stream/status)" == *'"watching":true'* ]] && { say "macOS hazır."; return 0; }
    sleep 1
  done
  say "macOS açıldı ama henüz yanıt vermiyor, birazdan hazır olur."
}

# Hyprland, tam ekran bir pencerenin olduğu çalışma alanında ikincisine izin vermez, motorun isteği
# de o zaman boşa gider: Mac kendi boş çalışma alanına alınır ve orada tam ekran yapılır.
hypr_full() {
  command -v hyprctl jq >/dev/null && [[ -n ${HYPRLAND_INSTANCE_SIGNATURE:-} ]] || return 0
  local win addr
  for _ in {1..40}; do
    win="$(hyprctl clients -j | jq -c '[.[]|select(.class=="reims-vgpu")][0]//empty')"
    [[ -n $win ]] && break; sleep 0.5
  done
  [[ -n $win ]] || return 0
  addr="$(jq -r .address <<<"$win")"
  if [[ "$(jq .fullscreen <<<"$win")" != 0 ]]; then   # zaten tam ekran: yalnızca ona geç
    [[ "$(hyprctl dispatch "hl.dsp.focus({ window = \"address:$addr\" })")" == ok ]] || hyprctl dispatch focuswindow "address:$addr" >/dev/null
    return 0
  fi
  # Lua yapılandırması (Hyprland 0.55+), olmazsa eski söz dizimi.
  if [[ "$(jq --argjson w "$(jq .workspace.id <<<"$win")" '[.[]|select(.workspace.id==$w)]|length' <<<"$(hyprctl clients -j)")" -gt 1 ]]; then
    [[ "$(hyprctl dispatch "hl.dsp.window.move({ workspace = \"emptynm\", window = \"address:$addr\" })")" == ok ]] ||
      hyprctl dispatch movetoworkspace "emptynm,address:$addr" >/dev/null
    sleep 0.4
  fi
  [[ "$(hyprctl dispatch "hl.dsp.focus({ window = \"address:$addr\" })")" == ok ]] || hyprctl dispatch focuswindow "address:$addr" >/dev/null
  sleep 0.4
  [[ "$(hyprctl activewindow -j | jq -r .address)" == "$addr" ]] || { say "Mac penceresi odağı alamadı (ekran kilitli olabilir). Sonra: $0 full"; return 0; }
  [[ "$(hyprctl dispatch 'hl.dsp.window.fullscreen({ action = "set" })')" == ok ]] || hyprctl dispatch fullscreen 0 >/dev/null
}

# Tam ekran mı, pencere mi: motor bunu yalnızca açılışta okur.
WINDOWED="$WSM_ROOT/runtime/config/gpu-desktop-window"
VNC_PW="$WSM_ROOT/runtime/config/guest/vnc-password"
VNC_OPEN="$WSM_ROOT/runtime/config/vnc-lan-open"

# Mac'in ev klasörü, SSH üzerinden (yalnızca bu bilgisayardan). ~/Linux hariç: o zaten bu bilgisayar.
MACDIR="$HOME/Mac"
files_off() { mountpoint -q "$MACDIR" || return 0; fusermount3 -u "$MACDIR" || fusermount3 -uz "$MACDIR"; rmdir "$MACDIR" 2>/dev/null; return 0; }
files_on() {
  command -v rclone >/dev/null || { say "rclone gerekli (Arch: sudo pacman -S rclone)" >&2; return 1; }
  mountpoint -q "$MACDIR" && return 0
  mkdir -p "$MACDIR"
  local port; port="$(sed -n 's/^ssh_port = \([0-9]*\).*/\1/p' "$WSM_ROOT/runtime/reims-ctl/vms/wsm-default/vm.toml")"
  rclone mount :sftp:/Users/wsm "$MACDIR" --daemon --config /dev/null --sftp-host 127.0.0.1 --sftp-port "${port:-2222}" --sftp-user wsm \
    --sftp-key-file "$WSM_ROOT/runtime/config/guest/id_ed25519" --sftp-known-hosts-file none --sftp-shell-type unix \
    --vfs-cache-mode writes --vfs-cache-max-size 2G --dir-cache-time 5s --exclude '/Linux/**' --exclude '/Linux *' --exclude '/Library/**' \
    --log-file "$WSM_ROOT/logs/mac-files.log" --volname Mac
}

case "${1:-}" in
  start|window)
    # İki kez tıklanınca tek açılış. -o: kilit açılan servise geçmez, yoksa hiç bırakılmazdı.
    if [[ -z ${MAC_LOCKED:-} ]] && command -v flock >/dev/null; then
      mkdir -p "$WSM_ROOT/logs"
      MAC_LOCKED=1 flock -n -o -E 75 "$WSM_ROOT/logs/mac-start.lock" "$0" "$@"; rc=$?
      [[ $rc == 75 ]] && { say "macOS zaten açılıyor, birkaç saniye bekle."; exit 0; }
      exit $rc
    fi
    unset MAC_LOCKED
    if [[ $1 == window ]]; then touch "$WINDOWED"; else rm -f -- "$WINDOWED"; fi
    vm_pid >/dev/null && say "macOS zaten açık: pencere/tam ekran seçimi sonraki açılışta geçerli olur."
    start_service && set_mode on && boot || exit 1
    [[ $1 == start ]] && hypr_full
    say "Klavyeyi Linux'a vermek ve geri almak: Ctrl+Alt+G" ;;
  apps)
    start_service && set_mode off && boot || exit 1
    if [[ -n ${2:-} ]]; then "$BIN/wsm" launch "$2"; else say "Uygulama açmak için: $0 apps com.apple.Safari"; fi ;;
  stop)
    files_off
    if vm_pid >/dev/null; then
      start_service || exit 1   # kapatmayı servis yapar; kapalıysa açılır
      say "macOS kapatılıyor..."
      api POST /api/vm/stop 130 >/dev/null
      for _ in {1..60}; do vm_pid >/dev/null || break; sleep 1; done
      # Fişi çekmek yok: macOS bir uygulamanın kaydet sorusunu bekliyor olabilir.
      vm_pid >/dev/null && { say "macOS kapanmadı. Açık bir pencere kaydetmeni bekliyor olabilir, bakıp yeniden dene." >&2; exit 1; }
    fi
    # Disk küçültülürken servis durdurulmaz.
    if pgrep -u "$UID" -f "$WSM_ROOT/runtime/reims-ctl/.*qemu-img" >/dev/null; then
      say "macOS kapandı. Disk küçültülüyor, bitince yeniden 'stop' çalıştır."; exit 0
    fi
    for p in $(service_pid); do kill -TERM "$p"; done
    for _ in {1..40}; do [[ -z "$(service_pid)" ]] && break; sleep 0.25; done
    say "macOS ve WSM kapalı." ;;
  full) hypr_full ;;
  shortcut)
    apps="${XDG_DATA_HOME:-$HOME/.local/share}/applications"; mkdir -p "$apps"
    self="$HERE/scripts/mac.sh"
    [[ $self != *[\"\`\$\\%]* ]] || { say "Klasör adındaki özel karakterler kısayolda kullanılamıyor." >&2; exit 1; }
    cat >"$apps/macos-wsm.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=macOS
Comment=Tam ekran macOS masaüstü
Exec=env MAC_NOTIFY=1 "$self" start
Icon=$HERE/assets/brand/wsm-256.png
Terminal=false
Categories=System;
Keywords=mac;apple;wsm;
Actions=stop;ui;files;

[Desktop Action stop]
Name=Mac'i güvenle kapat
Exec=env MAC_NOTIFY=1 "$self" stop

[Desktop Action ui]
Name=Mac uygulamaları ve ayarlar
Exec=env MAC_NOTIFY=1 "$self" ui

[Desktop Action files]
Name=Mac dosyaları
Exec=env MAC_NOTIFY=1 "$self" files
DESKTOP
    command -v update-desktop-database >/dev/null && update-desktop-database -q "$apps"
    say "Uygulama menüsüne \"macOS\" eklendi." ;;
  ui)
    start_service || exit 1
    if [[ -x $BIN/WsmManager ]]; then setsid nohup "$BIN/WsmManager" >/dev/null 2>&1 </dev/null & else xdg-open "$API/"; fi ;;
  install)
    [[ -n ${2:-} ]] || { say "Kullanım: $0 install <dosya.dmg | uygulama adı>" >&2; exit 2; }
    vm_pid >/dev/null || { say "macOS kapalı. Önce: $0 start" >&2; exit 1; }
    if [[ -e $2 ]]; then exec "$BIN/wsm" install "$(readlink -f "$2")"; fi
    command -v jq >/dev/null || { say "jq gerekli" >&2; exit 1; }
    # Homebrew'un açık kataloğu: Intel dosyasının geliştiricideki adresi ve özeti.
    token="$(tr 'A-Z _' 'a-z--' <<<"$2" | tr -cd 'a-z0-9-')"
    entry="$(curl -fsS -m 20 "https://formulae.brew.sh/api/cask/$token.json" 2>/dev/null)" || { say "\"$2\" katalogda yok. Adına bak: https://formulae.brew.sh/cask/" >&2; exit 1; }
    url="$(jq -r '.variations.tahoe.url // .url' <<<"$entry")"; sum="$(jq -r '.variations.tahoe.sha256 // .sha256' <<<"$entry")"
    [[ $url == https://* && ! $url =~ arm64|aarch64 ]] || { say "\"$2\" için Intel sürümü yok." >&2; exit 1; }
    file="$WSM_ROOT/cache/downloads/$token-$(basename "${url%%[?#]*}")"; mkdir -p "$(dirname "$file")"
    say "$(jq -r '.name[0] + " " + .version' <<<"$entry") indiriliyor (yarıda kalırsa aynı komut sürdürür)..."
    curl -fL -# -C - -o "$file" "$url" || exit 1
    [[ $sum == no_check ]] || sha256sum -c --status <<<"$sum  $file" || { rm -f -- "$file"; say "İndirilen dosya katalogdakiyle aynı değil, silindi." >&2; exit 1; }
    "$BIN/wsm" install "$file" && rm -f -- "$file" ;;
  files)
    if [[ ${2:-} == off ]]; then files_off; say "$MACDIR kaldırıldı."; exit 0; fi
    vm_pid >/dev/null || { say "macOS kapalı. Önce: $0 start" >&2; exit 1; }
    files_on || exit 1
    say "Mac'in dosyaları: $MACDIR"
    ls "$MACDIR/Downloads" >/dev/null 2>&1 || say "Masaüstü/Belgeler/İndirilenler için Mac'te bir kez: System Settings > General > Sharing > Remote Login (i) > Allow full disk access for remote users"
    [[ -n ${2:-} ]] || xdg-open "$MACDIR" >/dev/null 2>&1 & ;;
  vnc)
    vm_pid >/dev/null || { say "macOS kapalı. Önce: $0 start" >&2; exit 1; }
    for v in vncviewer:127.0.0.1::5915 gvncviewer:127.0.0.1::5915 remote-viewer:vnc://127.0.0.1:5915; do
      command -v "${v%%:*}" >/dev/null && { setsid nohup "${v%%:*}" "${v#*:}" >/dev/null 2>&1 </dev/null & exit 0; }
    done
    say "VNC görüntüleyici yok. Adres: 127.0.0.1:5915" ;;
  vnc-lan)
    ip="$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')"
    case "${2:-}" in
      on)
        if [[ ${3:-} == sifreli ]]; then
          mkdir -p "$(dirname "$VNC_PW")"; rm -f -- "$VNC_OPEN"
          # Karışan harfler (0/O, 1/l) yok; VNC şifresi en çok 8 karakterdir.
          pw="$(LC_ALL=C tr -dc 'a-km-zA-HJ-NP-Z2-9' </dev/urandom | head -c 8)"
          (umask 077; printf '%s' "$pw" >"$VNC_PW"); chmod 600 "$VNC_PW"
          say "Adres: $ip:5916   Şifre: $pw"
        else
          rm -f -- "$VNC_PW"; touch "$VNC_OPEN"
          say "Adres: $ip:5916   (şifresiz)"
          say "DİKKAT: bu ağdaki herkes Mac'i ve ~/Linux üzerinden Linux dosyalarını kullanabilir."
          say "Yalnızca güvendiğin ev ağında aç, işin bitince: $0 vnc-lan off"
        fi
        say "Etkinleşmesi için macOS'u yeniden başlat: $0 stop; $0 start" ;;
      off) rm -f -- "$VNC_PW" "$VNC_OPEN"; say "Ağdan VNC, macOS'un sonraki açılışında kapalı olacak." ;;
      *) if [[ -s $VNC_PW ]]; then say "Ağdan VNC: açık, şifreli ($ip:5916)"; elif [[ -e $VNC_OPEN ]]; then say "Ağdan VNC: açık, ŞİFRESİZ ($ip:5916)"; else say "Ağdan VNC: kapalı"; fi
         say "Kullanım: $0 vnc-lan on|off   (şifreyle: $0 vnc-lan on sifreli)" ;;
    esac ;;
  status)
    if p="$(vm_pid)"; then say "macOS:  çalışıyor (pid $p)"; else say "macOS:  kapalı"; fi
    if service_up; then
      say "Servis: çalışıyor"
      [[ "$(api GET /api/settings/desktop-mode)" == *'"gpu_desktop":true'* ]] && say "Mod:    tam masaüstü" || say "Mod:    ayrı pencereler"
    else say "Servis: kapalı"; fi ;;
  *)
    sed -n '2,/^set -/{/^set -/d;s/^# \{0,1\}//;p}' "${BASH_SOURCE[0]}"; exit 2 ;;
esac
