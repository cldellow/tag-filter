# tag-filter

A faster alternative to `osmium tags-filter`, authored by Claude.

It takes the same filter arguments and writes the same objects, keeping referenced objects the way osmium does without `-R`. See [Speeding up osmium](https://www.furfle.com/blog/speeding-up-osmium) for more context.

Minimal testing has been done. YMMV, use at your own risk.

# Releases

Each release has static Linux binaries for x86 and ARM:

```bash
curl -fsSL -o tag-filter https://github.com/cldellow/tag-filter/releases/latest/download/tag-filter-x86
chmod +x tag-filter
```

Swap `x86` with `arm` for ARM builds.

# Use

Input file, then filters, then `-o` for the output:

```bash
./tag-filter planet-latest.osm.pbf nwr/boundary=administrative,national_park,protected_area,place nwr/place wr/leisure=park,nature_reserve wr/landuse=winter_sports r/site=piste wr/sport=skiing -o areas.osm.pbf
```

There's no `-O`: it overwrites the output file.

# Compared with osmium

On Canada (6.5 GB) with a filter like the above, on 4 cores:

| | Time | Memory |
|---|---|---|
| tag-filter | 18 s | 0.7 GB |
| patched osmium | 31 s | 2.3 GB |
| stock osmium 1.19.1 | 160 s | 2.3 GB |

The outputs held the same 14,380,481 objects.

# How to build

Needs cmake, protozero and libdeflate (on Debian/Ubuntu: `cmake libprotozero-dev libdeflate-dev`).

```bash
cmake -S . -B build && cmake --build build
```

`test/compare.sh` checks its output against osmium's.

# License

MIT, see `LICENSE`.
