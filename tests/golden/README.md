Archives written by earlier versions of the library and by the current one. `test_golden_archives.cpp` opens
them all, so a change that breaks an existing archive fails the tests.

- `flags_*`: 2a151b7, the first format with feature flags; its journal had another layout and is not read any more
- `images_*`: 388fca3, the last version whose journal holds block images
- `operations_*`: the journal holds operations, one archive for each codec
- `features*`: shared and byte-shuffled blocks, codecs chosen by the data

A `_killed` archive was copied together with its journal while it was open.

The files are never regenerated. A new format gets new files, written by `tests/tools/golden_archive.cpp`.
