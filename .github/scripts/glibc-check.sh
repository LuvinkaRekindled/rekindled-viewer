#!/bin/bash
# Usage: glibc-check.sh <package.tar.xz> [max glibc, default 2.39]
# Lists the newest GLIBC / GLIBCXX / CXXABI symbol version each ELF file in a Linux package needs and exits 1 when a file needs a
# glibc newer than the maximum (a package built on a newer distribution does not start on an older one).
TAR=$1; MAXG=${2:-2.39}
W=$(mktemp -d /tmp/glibc-check.XXXXXX)
tar -xJf "$TAR" -C "$W"
fail=0
while IFS= read -r f; do
  file -b "$f" | grep -q '^ELF' || continue
  out=$(objdump -T "$f" 2>/dev/null)
  g=$(echo "$out" | grep -o 'GLIBC_[0-9][0-9.]*' | sed 's/GLIBC_//' | sort -Vu | tail -1)
  x=$(echo "$out" | grep -o 'GLIBCXX_[0-9][0-9.]*' | sed 's/GLIBCXX_//' | sort -Vu | tail -1)
  c=$(echo "$out" | grep -o 'CXXABI_[0-9][0-9.]*' | sed 's/CXXABI_//' | sort -Vu | tail -1)
  printf '%-8s %-9s %-8s %s\n' "${g:--}" "${x:--}" "${c:--}" "${f#$W/}"
  if [ -n "$g" ] && [ "$(printf '%s\n%s\n' "$g" "$MAXG" | sort -V | tail -1)" != "$MAXG" ]; then fail=1; echo "  ^ needs glibc $g (max $MAXG)"; fi
done < <(find "$W" -type f)
rm -rf "$W"
echo "glibc columns: GLIBC GLIBCXX CXXABI (max allowed glibc $MAXG)"
[ $fail = 0 ] && echo GLIBC_CHECK_OK || echo GLIBC_CHECK_FAILED
exit $fail
