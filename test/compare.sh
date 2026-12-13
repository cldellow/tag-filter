#!/bin/bash
# Run tag-filter and osmium tags-filter with the same filters on INPUT and
# check that they write the same objects (as sorted OPL, metadata included).
#
#   test/compare.sh TAG_FILTER INPUT.osm.pbf FILTER...
set -euo pipefail

tag_filter=$1
input=$2
shift 2
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

/usr/bin/time -f "tag-filter: %e s, %M KB" "$tag_filter" "$input" "$@" -o "$out/mine.osm.pbf"
/usr/bin/time -f "osmium tags-filter: %e s, %M KB" osmium tags-filter -O "$input" "$@" -o "$out/osmium.osm.pbf"

osmium fileinfo -e "$out/mine.osm.pbf" | grep -q "Objects ordered (by type and id): yes"
osmium cat -f opl "$out/mine.osm.pbf" -o - | sort > "$out/mine.opl"
osmium cat -f opl "$out/osmium.osm.pbf" -o - | sort > "$out/osmium.opl"
if ! cmp -s "$out/mine.opl" "$out/osmium.opl"; then
    echo "outputs differ:"
    diff "$out/mine.opl" "$out/osmium.opl" | head -20
    exit 1
fi
echo "same $(wc -l < "$out/mine.opl") objects; sizes: $(stat -c %s "$out/mine.osm.pbf") (tag-filter), $(stat -c %s "$out/osmium.osm.pbf") (osmium)"
