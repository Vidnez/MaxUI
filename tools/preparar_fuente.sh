#!/bin/bash
set -euo pipefail
SRC="${1:-}"
DST="${2:-}"
[ -d "$SRC" ] || { echo "Uso: $0 <carpeta de montaje> <carpeta destino absoluta>"; exit 1; }
[ -n "$DST" ] || { echo "Falta la carpeta destino"; exit 1; }
mkdir -p "$DST"
DST="$(cd "$DST" && pwd)"
cd "$SRC"
ROOTS=(".system/res" ".system/rgb30/bin" ".system/rgb30/paks" "Tools/rgb30" "Emus/rgb30/P8-NATIVE.pak" "Roms" "Bios/GB/palettes")
for r in "${ROOTS[@]}"; do
  if [ ! -e "$r" ]; then echo "omitido (no existe): $r"; continue; fi
  find "$r" -type f \( -name "*.sh" -o -name "*.cfg" -o -name "*.txt" -o -name "*.pal" -o -name "*.wav" -o -name "*.png" \) \
    ! -name ".DS_Store" ! -name "LICENSE.txt" ! -name "netctl.sh" ! -name "smartwifi.sh" ! -path "*/Files.pak/res/*" -print0 | cpio -0pdm "$DST" 2>/dev/null
done
if [ -d "Emus/rgb30/NDS.pak" ]; then
  find "Emus/rgb30/NDS.pak" -maxdepth 1 -type f -name "*.sh" -print0 | cpio -0pdm "$DST" 2>/dev/null
fi
if [ -f "Bios/README.txt" ]; then
  printf 'Bios/README.txt\0' | cpio -0pdm "$DST" 2>/dev/null
fi
echo
echo "Archivos copiados: $(find "$DST" -type f | wc -l | tr -d ' ')"
echo "Archivos de mas de 300 KB (revisalos):"
find "$DST" -type f -size +300k -exec ls -la {} \; | awk '{print "  " $5 "  " $9 " " $10 " " $11}'
echo
echo "Carpetas de primer nivel:"
ls -A "$DST"
