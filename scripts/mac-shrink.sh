#!/usr/bin/env bash
# macOS disk dosyasını küçültür: yalnızca dolu blokları yeni bir dosyaya yazar. macOS kapalı olmalı.
# Eski dosya, yenisi bire bir aynı çıkmadan silinmez.
set -euo pipefail
ROOT="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/.." && pwd)"
VM="$ROOT/runtime/reims-ctl/vms/wsm-default"; D="$VM/disk.qcow2"; N="$VM/disk.new.qcow2"
Q="$ROOT/runtime/reims-ctl/qemu/current/bin/qemu-img"
# Önce değişkene: pipefail ile "grep -q", yazan program susturulunca yanlış yere "hayır" der.
state="$("$ROOT/scripts/mac.sh" status)"
[[ $state == *"macOS:  kapalı"* ]] || { echo "Önce macOS'u kapat: scripts/mac.sh stop" >&2; exit 1; }
[[ ! -e $N ]] || { echo "Yarım kalmış bir dosya var: $N. Bakıp sil, sonra yeniden dene." >&2; exit 1; }
inside="$("$Q" snapshot -l "$D")"
[[ -n $inside ]] && { echo "Diskin içinde anlık görüntü var; küçültmek onları silerdi." >&2; exit 1; }
compgen -G "$VM/snapshots/*" >/dev/null && echo "Not: geri yükleme noktaları diskin eski hâlini tutar; onlar silinmeden yer tam açılmaz."
used=$(du -sk "$D" | cut -f1); free=$(df -k --output=avail "$VM" | tail -1)
(( free > used + 2097152 )) || { echo "Boş yer yetmiyor: en az $(( (used + 2097152) >> 20 )) GB gerekli." >&2; exit 1; }
trap 'rm -f -- "$N"' EXIT   # yalnızca bu betiğin yaptığı yarım dosya
echo "Yazılıyor..."; "$Q" convert -O qcow2 "$D" "$N"
echo "Karşılaştırılıyor..."; "$Q" compare "$D" "$N"; "$Q" check "$N" | head -1
sync -f "$N"; mv -f -- "$N" "$D"; trap - EXIT
echo "Bitti: $(( used >> 20 )) GB -> $(( $(du -sk "$D" | cut -f1) >> 20 )) GB"
