# Locking & concurrency

`INDEX/lock` coordinates writers. The rule: **reads take no lock; writers take
an exclusive flock for the duration of one mutating op.** A long-lived reader
(for example `ais --serve`) therefore never blocks the CLI or an agent.

## Model

- `store_open` opens the lock file but does **not** lock it. Any number of
  readers (`get`, `find`, `dump`, `keys`, `where`, `stats`) run at once.
- Each mutating op takes `store_wlock` (blocking `flock(LOCK_EX)`) and releases
  with `store_wunlock`: `put`, `add`, `set`, `del`, `del-under`, `update`, `compact`
  (and `import` and `doc`, which go through `put`; an import holds the lock across
  one batch of up to 256 puts, feed.c). Writers serialize; a second
  writer waits rather than failing.
- `untag` is a LOOP of writers, not one: it collects ids lock-free, then takes
  and releases the lock once per record (through `update`, or directly around the
  `post_remove` that prunes a stale posting entry). It is not atomic as a whole,
  which is what lets a long untag interleave with other writers instead of
  holding the index for the duration. A record filed under the key by a
  concurrent writer mid-untag gets a higher id than the cursor, so the next batch
  picks it up and untags it too: the pass ends when a batch comes back empty,
  not at a snapshot taken when it started.
- `next_id` is **disk-authoritative**. A writer calls `store_load_next_id` under
  the lock before assigning an id, and compaction before writing the counter back,
  so two processes never hand out the same one.
  `store_close` does *not* save `next_id` (each write already did, under the
  lock); re-saving a stale in-memory value would clobber a concurrent writer.
- **Only a writer holding the lock sets the handle's `next_id`.** A read that needs
  the counter (the timeline and `ais_row`, to size-check `off`) asks
  `store_peek_next_id`, which leaves the handle alone.
- **One handle per thread.** A flock belongs to the open file, so two threads on
  one handle both hold it and the lock separates nothing: 20,000 records imported
  beside a saving thread got 16,425 ids. A background call opens its own handle on
  the same directory and closes it (`embed.h`; the app's `_offThread`, the Windows
  Host thread in `serve.c`).

## What a lock-free reader can observe

A read concurrent with a write may catch the store's last line half-appended.
That is the same graceful degradation the plain-text design accepts elsewhere:
one torn line, recoverable, never silent corruption. The `off` accelerator is
re-checked against the line's id on every lookup, so a stale `off` falls back to
a full scan instead of returning wrong data.

## Why reads are not locked

Unix convention: readers do not take exclusive locks (that is the Windows
mandatory-lock model). Concurrent reads are the common case for a personal
memory reached at once from the CLI, the GUI, and an agent.

## Files / API

- `INDEX/lock` is the flock target (an empty file).
- `store_wlock` / `store_wunlock` / `store_load_next_id` / `store_peek_next_id` in
  `store.c`; see
  `LAYOUT.md` for the rest of the on-disk layout.
