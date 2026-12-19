# The card's file system on a Mac

`modules/fat32lib`, unchanged, on disk images instead of a card, with the address
and undefined-behaviour sanitizers on.

```
./run.sh /tmp/fat-host
```

It counts the sector writes of a few ordinary jobs, and the commands they took, then makes four volumes do
four thousand things each -- files written, grown, renamed and removed, in and
out of directories -- remembering what should be there. macOS's `fsck_msdos` must
have nothing to say about them, and macOS must read back the same files with the
same dates. Then
the power goes in the middle, at eighteen different writes, and what is left may
be untidy in the four ways `run.sh` names and in no other. `CUTS` names other writes.

`run.sh OUTDIR FILE.c` does the same to another version of fat32lib.c, which is
how a change is measured. Nothing needs `sudo`.
