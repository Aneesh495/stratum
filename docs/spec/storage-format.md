# StrataFS v1 disk format

The format uses little-endian fields and 4,096-byte blocks. The active layouts are in [stratafs.h](../../include/kernel/stratafs.h) and [journal.h](../../include/kernel/journal.h).

| Blocks | Contents |
| --- | --- |
| 0 | Reserved |
| 1 | Filesystem superblock and CRC32 |
| 2 | Block allocation bitmap |
| 3 | Inode allocation bitmap |
| 4 to 67 | Inode table, 32 records of 128 bytes per block |
| 68 to 579 | Journal superblock and circular redo records |
| 580 onward | Directory, file, and indirect blocks |

Inode zero is reserved and inode one is the root. Inodes have 12 direct pointers and one 1,024-entry indirect block. Zero block pointers in regular files read as holes. Each directory block contains sixteen fixed 256-byte entries. A zero inode field marks a free slot. An inode generation protects stale in-memory references after reuse.
File and directory renames commit as one transaction. Moving a directory across
parents changes its `..` entry and both parents' link counts. The move rejects
cycles, and replacement of a directory requires an empty closed destination.
`rmdir` removes an empty closed directory. Hard links name the same regular
inode. Symbolic links store an absolute path of up to 255 bytes. Resolution
follows at most eight links. The directory entry type for a symbolic link is 3.

Unlinking an open file, or replacing its last name by rename, sets the inode's
orphan flag and clears its link count in the namespace transaction. Open
descriptors retain the inode until final close. After journal replay, mounting
reclaims orphan inodes only after checking that no directory still references
them. The independent checker expects this recovery to finish before it checks
a volume interrupted with open unlinked files.

The journal publishes one pending transaction at a time. Commit writes a checksummed descriptor and block images, flushes, writes a commit record, and flushes again. It then persists the pending journal range before touching the home blocks. After checkpointing and flushing the home blocks, it clears the pending range and flushes the journal header. The filesystem serializes this sequence with its inode and bitmap updates.

Recovery validates the published descriptor, sequence, unique targets, commit record, and payload checksum before changing home blocks. A corrupt published transaction rejects the mount. Format-on-mount requires an all-zero volume. A legacy journal with matching head and tail can be upgraded. Invalid legacy filesystem inodes require offline inspection.

`scripts/test_recovery.py` tests a VM interruption after the published range is durable and before home writes. This is a QEMU process-interruption test. The storage device's flush behavior defines the durability boundary.
`make test-storage-crash` repeats ten interruption points ten times each and
records the expected old or new record, replay result, and disk hashes.

The offline checker walks inode parent relationships back to root. It
checks namespace reachability, directory cycles, duplicate names, entry
types, dot entries, link counts, block ownership, and allocation counts.
`make test-storage-mixed` runs 128,006 checked operations against a
disposable volume, reboots it, verifies a durable fixture, and checks
that six deliberately corrupted copies are rejected. The separate WAL
model exercises 5,000 simulated crash states and 1,500 corrupted states.
The host test suite also links the production journal against a memory-only
block device. It exhaustively enumerates which whole-block writes in each
unflushed group persist across cuts, for transactions of one to four blocks,
both at the start of the log and across the circular boundary. It checks
the complete old or new home image, a second mount without any additional
writes, and rejection of a checksummed descriptor with duplicate targets
before changing home blocks. A second campaign injects errors at every write
and flush in those same transaction traces, both before the operation takes
effect and after an effect whose acknowledgement is lost. It checks that
the live journal stops accepting work immediately, then exhaustively
enumerates surviving volatile block writes before remounting. For one- to
four-block transactions, the suite covers 224 device-error injections and
832 additional persistence states, in addition to 424 normal persistence
states. Recovery must produce exactly the old or the published new image,
including unrelated blocks, and a second mount must be idempotent. This is
a bounded atomic-block model, not evidence about torn sectors, firmware
failures or physical power-loss behavior.

`make test-storage-namespace` checks directory moves, link identity, bounded symbolic links, and open-unlinked files across guest interruptions.


## Caching and temporary files

StrataFS caches up to 16 clean disk blocks with LRU eviction. Journal
transactions hold a separate bounded array of pinned dirty copies.
Reads inside a transaction see those copies first. Their capacity
does not depend on free slots in the read cache. Home writes invalidate
the matching clean copies under the filesystem mutex. The cache campaign
fills the read cache, writes across two adjacent blocks in one
transaction, and checks the exact bytes after reboot. A timed-out block request reports an
error after reset acknowledgment. The caller owns retry policy. A failed journal flush stops further
mutations until remount. The cache campaign injects a real backend flush
failure, verifies the old file after reboot, and checks that a retried
commit survives the next boot. [QEMU block fault injection](https://qemu.readthedocs.io/en/v11.0.0/devel/testing/blkdebug.html)

The volatile mount at `/tmp` supports directories, sparse regular files,
rename and open-unlinked handles. It allows 128 objects, at most 16
pages per file and 256 allocated data pages across the mount. Reboot
clears it. Hard and symbolic links are supported by StrataFS.
