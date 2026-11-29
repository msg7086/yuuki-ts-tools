# Dependencies

## libaribcaption

- Upstream: <https://github.com/xqq/libaribcaption>
- Revision: `27cf3cab26084d636905335d92c375ecbc3633ea` (1.1.1)
- License: MIT; full notice in [libaribcaption.LICENSE](libaribcaption.LICENSE).
- Fetched by CMake; only the decoder is built. No renderer or dependency tests.
- The offline build override accepts an existing checkout at the same revision.
- The decoder builds [our extended DRCS table](b24_drcs_conv.cpp). The first
  group is the upstream table at the pinned revision. When updating the
  decoder, refresh that group and drop any duplicate hashes from the second.
  Upstream values take precedence where the two tables disagree.
- The second group adds 197 bitmap MD5 to Unicode mappings from
  [Piro77/arib2ass at ff8571d7](https://github.com/Piro77/arib2ass/blob/ff8571d7b7465e97da529d363a00b25e7a29b5c5/drcs_conv.ini).
  Five use private-use code points intended for the source table's font.

## TinyXML2

- Upstream: <https://github.com/leethomason/tinyxml2>
- Version: 11.0.0, as declared by `tinyxml2.h`.
- Upstream revision: `9148bdf719e997d1f474be6bcc7943881046dba1` (tag `11.0.0`).
- License: zlib-style; the complete notice is retained in both source files.
- Vendored sources: [tinyxml2.cpp](tinyxml2/tinyxml2.cpp) and
  [tinyxml2.h](tinyxml2/tinyxml2.h).
- Local modification: `XMLDocument::Identify` and its caller preserve all
  whitespace-only text nodes inside elements in `PEDANTIC_WHITESPACE` mode,
  including gaps between sibling spans and around comments/CDATA. Upstream
  11.0.0 only preserves whitespace in otherwise empty elements. Document-level
  whitespace handling and the other whitespace modes are unchanged.

The project's MIT license is in [LICENSE.txt](../LICENSE.txt).
