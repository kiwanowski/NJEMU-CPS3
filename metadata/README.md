# Game metadata

`cps3.tsv` is the source for the titles and flags the file browser shows. The
build turns it into `game_metadata.cps3` (runtime binary) and
`gamelist_cps3.txt` (supported-games list) with `njemu-tool game-metadata`.
Do not edit the generated files; edit the TSV and rebuild.

The ROM sets themselves (files, CRCs, keys, speed-up addresses) live in
`src/cps3/cps3_games.c`, generated from FinalBurn Neo's `d_cps3.cpp`. Every
set there should have a row here.

## Columns

- `name`: lowercase set name, as in `cps3_games.c`;
- `title_en`: English browser title (mandatory);
- `title_ja`, `title_zh_hans`, `title_zh_hant`: localized titles, empty to
  fall back to English;
- `display_flags`: `|`-separated `not_work`, `bootleg` and/or `hack`;
- `core_flags`: unused for CPS3, leave empty;
- `aux_name`: parent set of a clone;
- `data0`, `data1`, `data2`: unused for CPS3, leave empty.

## Encoding

The TSV is UTF-8. Non-ASCII titles must be representable by the UI font: the
build feeds the TSV into the glyph table generation and fails otherwise.
