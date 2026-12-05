#!/bin/sh
# Install or check the ud_iq4xs chat-template overlay.  The overlay is the
# pack's template plus the inline-reasoning hoist; see README.md.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
pack=${PACK:-/opt/models/strata/packs/ud_iq4xs/tokenizer}
target="$pack/chat_template.jinja"
overlay="$here/chat_template.jinja"
want=$(sha256sum "$overlay" | cut -d' ' -f1)

usage() {
    echo "usage: $0 --check|--install" >&2
    exit 2
}

[ -f "$overlay" ] || { echo "overlay missing: $overlay" >&2; exit 2; }
[ -f "$target" ] || { echo "pack template missing: $target" >&2; exit 2; }

case "${1:-}" in
    --check)
        got=$(sha256sum "$target" | cut -d' ' -f1)
        if [ "$got" = "$want" ]; then
            echo "overlay installed: $want"
            exit 0
        fi
        echo "overlay NOT installed: target $got, overlay $want" >&2
        exit 1
        ;;
    --install)
        backup="$target.pre-overlay.$(date +%Y%m%dT%H%M%S)"
        cp -p "$target" "$backup"
        install -m 0644 "$overlay" "$target"
        echo "installed $want"
        echo "backup $backup"
        echo "restart strata.service to load it"
        ;;
    *)
        usage
        ;;
esac
