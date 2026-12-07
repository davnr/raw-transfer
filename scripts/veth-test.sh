#!/usr/bin/env bash
#
# veth-test.sh — Crea/rimuove una coppia di interfacce virtuali (veth) per
# provare raw-transfer su una singola macchina, senza cavi né switch.
#
# Uso:
#   sudo ./scripts/veth-test.sh up       # crea veth0 <-> veth1 e le attiva
#   sudo ./scripts/veth-test.sh down     # elimina la coppia
#        ./scripts/veth-test.sh status   # mostra lo stato (root non serve)
#
# Variabili d'ambiente:
#   IF_A=veth0  IF_B=veth1     nomi delle due estremità
#
# Note:
#   - Non serve assegnare indirizzi IP: raw-transfer lavora a livello 2
#     (frame Ethernet grezzi), gli bastano le due interfacce UP.
#   - L'MTU a 9000 lo alza e lo ripristina il programma stesso.
#   - Lo script è idempotente: se la coppia esiste già, la riattiva.
#   - "down" elimina solo interfacce di tipo veth: non può cancellare
#     per errore una scheda di rete fisica.

set -euo pipefail

IF_A="${IF_A:-veth0}"
IF_B="${IF_B:-veth1}"

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname -- "$SCRIPT_DIR")"
BIN="$REPO_DIR/bin/raw-transfer"

die()  { printf 'errore: %s\n' "$*" >&2; exit 1; }
info() { printf '%s\n' "$*"; }

usage() {
    sed -n '3,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

iface_exists() { ip link show "$1" >/dev/null 2>&1; }
is_veth()      { ip -d link show "$1" 2>/dev/null | grep -q 'veth'; }

need_ip() {
    command -v ip >/dev/null 2>&1 || die "comando 'ip' non trovato (pacchetto iproute2)"
}

need_root() {
    if [ "$(id -u)" -ne 0 ]; then
        die "servono i privilegi di root: sudo $0 $*"
    fi
}

check_names() {
    [ "$IF_A" != "$IF_B" ] || die "IF_A e IF_B devono essere nomi diversi"
    [ "${#IF_A}" -le 15 ] || die "nome troppo lungo: $IF_A (max 15 caratteri)"
    [ "${#IF_B}" -le 15 ] || die "nome troppo lungo: $IF_B (max 15 caratteri)"
}

show_pair() {
    info ""
    info "Coppia pronta:"
    for n in "$IF_A" "$IF_B"; do
        # Parsing da "ip" (non da /sys: dentro un network namespace /sys può
        # mostrare le interfacce del namespace originale).
        local line mac mtu state
        line="$(ip -o link show "$n")"
        mac="$(printf '%s\n' "$line" | sed -n 's/.*link\/ether \([0-9a-fA-F:]*\).*/\1/p')"
        mtu="$(printf '%s\n' "$line" | sed -n 's/.* mtu \([0-9][0-9]*\).*/\1/p')"
        state="$(ip -br link show "$n" | awk '{print $2}')"
        printf '  %-8s MAC %-17s MTU %-5s %s\n' "$n" "${mac:-?}" "${mtu:-?}" "${state:-?}"
    done
}

print_next_steps() {
    info ""
    info "Prossimi passi (due terminali, entrambi con sudo):"
    info ""
    info "  # terminale 1 — RICEVENTE, nella cartella di destinazione"
    info "  cd /percorso/destinazione && sudo \"$BIN\""
    info "  #   seleziona $IF_A  ->  premi R"
    info ""
    info "  # terminale 2 — MITTENTE, nella cartella con il file"
    info "  cd /percorso/sorgente && sudo \"$BIN\""
    info "  #   seleziona $IF_B  ->  premi I  ->  scegli file/cartella  ->  premi S"
    info ""
    info "  Pulizia:  sudo $0 down"
    if [ ! -x "$BIN" ]; then
        info ""
        info "  ATTENZIONE: binario non trovato in $BIN"
        info "  Compilalo prima con:  make -C \"$REPO_DIR/code\""
    fi
}

cmd_up() {
    need_root up
    need_ip
    check_names

    if iface_exists "$IF_A" && iface_exists "$IF_B"; then
        is_veth "$IF_A" && is_veth "$IF_B" \
            || die "$IF_A/$IF_B esistono ma non sono veth: non le tocco"
        info "La coppia $IF_A <-> $IF_B esiste già: la riattivo."
    elif iface_exists "$IF_A" || iface_exists "$IF_B"; then
        local n
        if iface_exists "$IF_A"; then n="$IF_A"; else n="$IF_B"; fi
        if is_veth "$n"; then
            die "esiste solo $n: esegui prima 'sudo $0 down'"
        else
            die "$n esiste ma non è una veth: rinominala o rimuovila manualmente"
        fi
    else
        info "Creo la coppia $IF_A <-> $IF_B ..."
        ip link add "$IF_A" type veth peer name "$IF_B"
    fi

    ip link set "$IF_A" up
    ip link set "$IF_B" up

    iface_exists "$IF_A" || die "$IF_A non è comparsa"
    iface_exists "$IF_B" || die "$IF_B non è comparsa"

    show_pair
    print_next_steps
}

cmd_down() {
    need_root down
    need_ip

    local removed=0
    for n in "$IF_A" "$IF_B"; do
        if iface_exists "$n"; then
            if is_veth "$n"; then
                ip link del "$n"
                info "Rimossa $n."
                removed=1
            else
                info "Saltata $n: non è una veth."
            fi
        fi
    done

    if [ "$removed" -eq 0 ]; then
        info "Nessuna interfaccia veth da rimuovere."
    fi
}

cmd_status() {
    need_ip
    for n in "$IF_A" "$IF_B"; do
        if iface_exists "$n"; then
            ip -br link show "$n"
        else
            printf '%-8s assente\n' "$n"
        fi
    done
}

case "${1:-up}" in
    up)             cmd_up ;;
    down)           cmd_down ;;
    status)         cmd_status ;;
    -h|--help|help) usage ;;
    *)              usage; exit 2 ;;
esac
