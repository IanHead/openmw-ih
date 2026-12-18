#!/usr/bin/env bash
set -euo pipefail

# Usage: check-appimage-glibc.sh APPDIR [MAX_GLIBC]
# Report the highest GLIBC_ symbol version required by every ELF file in an
# AppDir (or extracted squashfs-root) and fail if any exceeds MAX_GLIBC
# (default 2.39, Ubuntu 24.04 LTS). Needs binutils (objdump) and file.
appdir="${1:?Usage: $0 APPDIR [MAX_GLIBC]}"
max="${2:-${OPENMW_MAX_GLIBC:-2.39}}"

version_gt() {
    [[ "$1" != "$2" && "$(printf '%s\n%s\n' "$1" "$2" | sort -V | tail -n 1)" == "$1" ]]
}

overall="0"
count=0
failures=0
while IFS= read -r -d '' path; do
    [[ -L "$path" ]] && continue
    [[ "$(head -c 4 -- "$path" 2>/dev/null | od -An -tx1 | tr -d ' \n')" == 7f454c46 ]] || continue
    count=$((count + 1))
    required="$(objdump -T -- "$path" 2>/dev/null \
        | grep -o 'GLIBC_[0-9][0-9.]*' | sed 's/^GLIBC_//' | sort -Vu | tail -n 1 || true)"
    [[ -n "$required" ]] || continue
    if version_gt "$required" "$overall"; then
        overall="$required"
    fi
    if version_gt "$required" "$max"; then
        echo "TOO NEW: GLIBC_${required} ${path#"${appdir}"/}" >&2
        failures=$((failures + 1))
    fi
done < <(find "$appdir" -type f -print0)

echo "Checked ${count} ELF files in ${appdir}; highest required GLIBC_${overall}; limit GLIBC_${max}."
if (( failures > 0 )); then
    echo "${failures} ELF file(s) require a glibc newer than ${max}." >&2
    exit 1
fi
