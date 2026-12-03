# Kernel-mediated copies from mapped files

The mapped-input experiment left active-file faults and retained-data lifetime
unresolved. Current native M4 profiles still spend about 41% of plain CPU in
positional reads. Before changing the private File boundary, characterize copying
mapped bytes into owned writable storage with `mach_vm_read_overwrite`.

Check complete/partial truncation, independent output after file writes/truncation
and unmapping, aligned and unaligned ranges, exact byte counts and destination
canaries. Ordinary mapped memcpy is the failing fault control; exact pread is
the owned-read control. A successful Mach return alone does not prove that its
destination remains independent of the backing file. No signal handler is added.

Use the fixed native build and host-configured compiler/cache/tools. Run the fault
guards against the old copy first, then add the kernel call. If any required
contract fails, preserve the failure and stop before engine integration or timing.
If contracts hold, compare the three complete copy-and-consume paths with the
shared measurement runner before considering reader integration. This primitive
may block and belongs on I/O, never the CPU ReadAvailable path.

The [Apple implementation](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/vm/vm_user.c)
propagates VM-copy status; file-fault handling, owned destination semantics and
speed still need native evidence. No public API/dependency or engine policy
changes. Preserve the ordinary controls and protected root edits.

## Result: reject this reader backend

On native M4, shared mappings plus the EOF check pass 128 native and 128 fatal
ASan/UBSan cases. Private mappings fail completed-write visibility; raw shared
mapped memcpy faults on truncation. These are warm-file characterizations,
not qualification of cold-file paging or concurrent mutation semantics.

The first seven-block screen repeatedly copies one range. Its aligned large
copies appear faster than pread. A second screen changes among 64 ranges and
consumes every output byte; all 126 records validate, but Mach loses every pair
in all six cases. Both source identity and working-set size change between the
screens, so this does not establish which caused the reversal.

| Changing-range case | Mach / pread speed | Mach / pread CPU | Faster pairs |
| --- | ---: | ---: | ---: |
| Aligned 16 KiB | 0.607 | 1.646 | 0/7 |
| Unaligned 16 KiB | 0.614 | 1.628 | 0/7 |
| Aligned 160,023 bytes | 0.784 | 1.276 | 0/7 |
| Unaligned 160,023 bytes | 0.428 | 2.336 | 0/7 |
| Aligned 1 MiB | 0.891 | 1.123 | 0/7 |
| Unaligned 1 MiB | 0.508 | 1.970 | 0/7 |

Do not integrate this primitive or run a full query matrix for it. The existing
engine and controls are unchanged. Source, exact images, receipts and both
screens are indexed under the research workspace's
`results/quixote-guarded-copy-20261105`; see
the evidence note.
