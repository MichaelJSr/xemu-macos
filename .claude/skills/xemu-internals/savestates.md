# Savestates

What a load must reset or keep is in `determinism.md` and `tcg.md`.

- **A snapshot's xemu data stays version 1; new fields go in tagged records after the thumbnail, inside its size** (`XEMU_SNAPSHOT_DISC_FP_TAG`). Older and upstream xemu read the v1 fields and ignore the rest, and every load skips the blob by its size. A version bump makes older readers drop the disc path as well, and their menu load then ejects the tray's disc. A menu load skips the disc dialog only on content (`xemu_disc_same_content`: the saved fingerprint, or an older snapshot's saved file unchanged since the save), never on path, size or XISO directory tables, since two builds can differ in one level file rewritten in place. → older builds lose the disc path and thumbnail of new snapshots; a state runs on a disc it wasn't saved with. `ui/xemu-snapshots.c`, `ui/xemu-disc-fingerprint.c`.
