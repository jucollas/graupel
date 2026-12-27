# graupel: design notes

graupel is a small analytic query engine for one machine: a columnar file
format with per-block min/max, a vectorized push-based executor, block
pruning, morsel-driven parallelism and a parallel hash join. It runs
TPC-H-derived Q1, Q3 and Q6 written as C++ plans (there is no SQL front end).
This document records the decisions, the alternatives that were rejected and
why, and answers the questions a reviewer is likely to ask. Measured numbers
are in [RESULTS.md](../results/ryzen5-3450u/RESULTS.md).

```
               C++ plan (Plan::scan(...).filter(...).join(...).aggregate(...))
                                      |
                                   Planner ------- binds expressions to physical types,
                                      |             rewrites text constants to dictionary codes,
                                      |             splits the plan into pipelines at breakers
                                      v
  pipeline 1 (build side):  Scan -> Filter -> HashBuild        (runs to completion first)
  pipeline 2 (probe side):  Scan -> Filter -> HashProbe -> ... -> Aggregate / Collect
                              ^
                              | morsels = (block, row range); a shared atomic counter hands
                              | them to worker threads, each with its own operator chain
                              |
          table file (.grpl):  [block 0: col 0 | col 1 | ...][block 1: ...] ... [footer]
                               footer = schema, dictionaries, offsets, min/max per block and column
```

## 1. Storage

**Format.** One file per table. Rows are split into blocks (default 65,536
rows). Inside a block every column is a contiguous, 64-byte-aligned chunk
(a PAX layout). The footer holds the schema, the dictionaries and, for every
block and column, the chunk's offset, size, minimum and maximum. Files are
read with `mmap`, so a scan reads only the chunks of the columns it needs and
the OS page cache plays the role of a buffer pool.

**Types.** Integers are int64. Decimals are int64 holding the unscaled value
(`12.34` with scale 2 is `1234`), so arithmetic is exact and as fast as
integer arithmetic; precision is limited to 18 digits, which covers TPC-H.
Dates are int32 days since 1970-01-01. Text is either dictionary-encoded or
stored plain (offsets + bytes).

**Dictionaries are global per column and sorted.** A sorted dictionary makes
codes order-preserving, so `l_shipmode < 'MAIL'` becomes a comparison of
uint32 codes, zone maps of codes are meaningful, and GROUP BY on dictionary
columns hashes or indexes 4-byte integers. Columns get a dictionary when they
have at most 65,536 distinct values (all low-cardinality TPC-H strings);
others (comments, names) stay plain, with string min/max.

Rejected alternatives:

- *Parquet or Arrow IPC as the file format.* Using them would add a large
  dependency and hide the part this project is meant to teach (how layout,
  zone maps and encodings are built). The format here is a deliberately
  simplified relative of Parquet: row groups ≈ blocks, column chunks, footer
  statistics.
- *One file per column.* Simpler to append, but a morsel would touch one file
  per column and pruning metadata would be spread out. PAX keeps a block's
  columns together while scans still read only the columns they need.
- *Per-block dictionaries.* Better compression for skewed data, but codes would
  not be comparable across blocks: every block would need its own rewritten
  predicate and the aggregation could not key on codes.
- *Floating-point decimals.* Faster to write, but results would depend on
  summation order, which changes with the number of threads. Exact results
  are what make the differential tests possible.
- *Heavier compression (bit-packing, frame-of-reference, RLE).* It would
  reduce memory traffic, which matters here (see E2), but it was not needed
  for the questions this project asks first. It is the most valuable next step
  for the storage layer.

**Cold data and prefetching.** With `mmap`, scanning a file that is not in
the page cache is a sequence of page faults. On each fault the kernel reads
around the faulting address (up to `read_ahead_kb`, 4 MB on this machine),
and in a PAX file that pulls in neighbouring columns the query does not need:
cold, Q6 read 626 MB of the 735 MB lineitem file to use 168 MB of
it. The scan therefore prefetches explicitly: for the blocks that survive
pruning it calls `madvise(MADV_WILLNEED)` on exactly the needed column
chunks, a few blocks ahead of the workers (at least 4 blocks, about 2 million
rows). A chunk whose first page is already resident (checked with `mincore`)
is skipped, so warm scans do not pay for it. Q6 then reads 177 MB
and runs 3.6× faster cold (E7). The remaining extra bytes come from
faults that still happen when a worker gets ahead of the prefetch.

Rejected alternatives:

- *`MADV_RANDOM` on the mapping* (no read-around). It reads only the needed
  bytes, but every page fault becomes a small read; in a trial it was slower
  than the prefetching above. The trial code was not kept, so no number is
  given for it here.
- *`pread` or `io_uring` into buffers the engine manages.* More control (and
  the right design for remote storage, see section 8), but it replaces the
  page cache with a buffer manager, which is a project of its own.

## 2. Execution

**Push-based pipelines.** A plan is cut into pipelines at pipeline breakers
(hash-join build, aggregation). A pipeline is `scan → operators → sink`;
the scan pushes batches through the operators into a sink. Each worker
thread has its own copy of the operator chain and its own local sink state;
only the sink's final `combine` touches shared state.

**Batches and selection vectors.** A batch is up to 2,048 rows (configurable)
of column vectors plus a selection vector listing the active rows. Scans are
zero-copy: vectors point straight into the mapped file. Filters do not copy
data; they shrink the selection vector (and keep the batch dense when every
row passes). Kernels address rows by physical position, so a filtered row is
never moved.

**Expressions are bound once per query.** The binder resolves columns, aligns
decimal scales (`l_quantity < 24` becomes a comparison with `2400`), folds
constants, flattens AND/OR, moves constants to the right (`5 < x` → `x > 5`)
and rewrites comparisons of dictionary columns with text constants into code
comparisons (or into TRUE/FALSE when the constant is absent). Arithmetic
checks for int64 overflow and raises an error rather than returning a wrong
answer. Kernels are templated loops over typed arrays, written to be
branch-free (selection kernels always write the row and advance the output
index only if it passes).

**Why batches and not one row at a time.** In a row-at-a-time (Volcano)
engine every row pays a virtual call per operator and an interpretation step
per expression node. A batch pays that once per 2,048 rows, and the inner
loops are simple enough for the compiler to keep values in registers, unroll
and vectorize. The repository keeps a row-at-a-time engine (`src/row/`) for
the comparison (E1) and as an independent implementation for testing.

**Aggregation.** Each worker aggregates into a private hash table; the
partial tables are merged by one thread at the end. Sums are kept as 128-bit
integers, so they are exact and identical for any number of threads, morsel
size and batch size. Two specializations came out of profiling Q1 with gprof:

- *Direct grouping.* When every group key is a dictionary code and the product
  of the dictionary sizes is at most 65,536, the combined code indexes an
  array (a perfect hash). Q1's `(l_returnflag, l_linestatus)` has 3 × 2 slots.
  Before it, hashing every row's group keys was the largest item in Q1's
  profile (`scripts/profile.sh` repeats such a profile).
- *Multi-lane sums.* With at most 16 groups, consecutive rows usually update the
  same accumulator, and each 128-bit add waits for the previous store. Rows are
  spread over four copies of the accumulators, summed at the end of the batch.

Rejected alternatives:

- *A shared concurrent hash table for aggregation.* With few groups (Q1 has 4)
  every thread would update the same cache lines. Thread-local tables plus a
  merge are contention-free and the merge is tiny when there are few groups.
  For millions of groups the serial merge would become the bottleneck; the
  standard fix is radix-partitioned aggregation with a parallel merge per
  partition, which is not implemented.
- *Pull-based (iterator) execution.* Kept only as the baseline. Push-based
  pipelines make it natural to give each thread its own chain and to run a
  morsel from scan to sink without materialization.
- *Compiling queries (JIT, as in HyPer/Umbra).* The hand-written Q1/Q6 loops in
  `src/tpch/tpch.cpp` stand in for what a compiler would generate; E1
  measures the gap. Vectorization was chosen because it is simpler to build,
  debug and profile, and because its main cost (materializing intermediate
  vectors in cache) matters less once queries are memory-bound.

## 3. Pruning

Before a pipeline runs, its filter (if it sits directly on the scan) is
checked against every block's min/max. `block_may_match` is conservative: it
understands `column op constant`, AND and OR, and answers "may match" for
everything else (NOT, column-vs-column, arithmetic), so it can skip work but
never change a result. Text comparisons use the dictionary codes or, for
plain text, the stored string min/max. Pruned blocks are counted and shown by
`--stats` and in every benchmark record.

Pruning works when a block's value range is narrow compared to the predicate.
In TPC-H's original order (by `l_orderkey`), every block contains ship dates
from almost the whole seven-year range, so a one-year predicate prunes
nothing. Sorting by `l_shipdate` gives each block a narrow range, and a
one-year range then reads about one seventh of the blocks (E5). Smaller
blocks prune more precisely but cost more metadata and more per-block
overhead (E6).

## 4. Parallelism

**Morsels.** A morsel is a range of rows inside one block (default 16,384
rows, so a 65,536-row block gives four). The list of surviving morsels is
built after pruning; workers take the next morsel with one `fetch_add` on a
shared atomic counter, which balances load automatically: a thread that got
cheap morsels (rows filtered out early) simply takes more of them. There is no
other synchronization in the parallel phase.

**Thread pool.** The calling thread is worker 0; the others wait on a
condition variable for the next task. Each pipeline runs as one parallel task
followed by a serial `combine` (merge aggregates, or finish the hash table).

Rejected alternatives:

- *Static partitioning (thread i gets blocks i, i+T, ...).* Simple, but with
  pruning or selective filters some threads finish early and idle.
- *Work-stealing deques.* Unnecessary when all work items are known up front:
  a single atomic counter is cheaper and cannot be unfair by more than one
  morsel.

## 5. Hash join (for Q3)

The build side runs first as its own pipeline: each worker collects its keys
and payload columns into private buffers. `combine` then sizes one table,
and in parallel every worker copies its buffers into place and links its
entries into bucket chains with an atomic `exchange` on the bucket head (no
locks). For inner joins a third parallel phase checks that build keys are
unique, because only N:1 joins are supported: the probe returns the first
match, which is only correct for unique keys. Q3's joins are both N:1
(lineitem → orders, orders → customer). The probe side looks up each active
row, narrows the selection vector to the rows that matched and, for inner
joins, scatters the payload columns into new vectors at the same physical
positions. Semi joins (used for `customer`'s market segment filter) only
narrow the selection vector.

ORDER BY and LIMIT are applied to the final result (the aggregated groups),
with a full stable sort followed by the limit. A bounded-heap top-k operator
would matter only for large results.

Rejected alternatives: a partitioned (radix) join, which pays off when the
build side does not fit in cache; here the build sides are small (orders
after filtering). Many-to-many joins were left out to keep the probe simple.

## 6. How do we know the results are correct?

Five independent checks, all automated:

1. **Reference implementation** (`tests/reference.cpp`): a deliberately naive
   interpreter that evaluates the *unbound* plan row by row on materialized
   values with 128-bit arithmetic. It shares no code with the binder,
   storage, evaluator, aggregation or join.
2. **Differential tests** (`tests/test_engine.cpp`): random tables (every type,
   tiny to medium, sorted or not, block sizes from 1 row) and random queries
   (nested AND/OR/NOT, arithmetic, BETWEEN, comparisons in both directions,
   group keys of every type, all aggregate functions). Every query runs on the
   vectorized engine with random threads (1-8), batch sizes (1-2,048), morsel
   sizes and pruning on/off, on the row engine, and on the reference; all must
   agree. Joins are tested the same way.
3. **Pruning soundness** (`tests/test_exec.cpp`): for random predicates, every
   block that pruning skips is scanned anyway and must contain no matching row.
4. **DuckDB** (`scripts/verify_tpch.py`, `scripts/fuzz_duckdb.py`): Q1, Q3 and
   Q6 must match both DuckDB's answer to the official query text and the
   published answers from `tpch_answers()` (SF 0.01 and SF 1), for every engine
   and many thread/batch/morsel settings. Random queries are exported as SQL
   and run in DuckDB. Decimals and integers are compared exactly; only `avg`
   (DOUBLE in DuckDB) uses a 1e-9 relative tolerance.
5. **Sanitizers** in CI: the whole test suite under AddressSanitizer +
   UndefinedBehaviorSanitizer and under ThreadSanitizer.

Benchmarks also compare every repetition's result with the first one, so a
measurement of a wrong answer is impossible.

## 7. Measurement method

- Optimized build (`-O3 -march=native`), the compiler and flags are recorded
  in every result line.
- Every configuration: 2 warm-up runs, then 15 timed repetitions (5 for the
  slow row engine, 7 for cold runs); medians with the 25th-75th percentile
  range, plus min and max in the raw data.
- Hardware counters (cycles, instructions, branch misses, L1d and LLC misses)
  through `perf_event_open`, one set per worker thread, user space only (the
  machine does not allow kernel profiling and has no `perf` binary; the
  counters are read by the benchmark itself). Function-level profiles were
  taken with gprof.
- Warm runs read the table from the page cache. Cold runs evict the file with
  `posix_fadvise(POSIX_FADV_DONTNEED)` before every repetition and check with
  `mincore` that it is gone.
- The measurements were taken on a laptop with a desktop session running, on
  battery power (recorded in `raw.jsonl`). For every experiment the runner
  records how many logical CPUs other processes kept busy, just before it and
  on average while it ran (CPU time of the whole machine from `/proc/stat`
  minus the CPU time of the runner and the programs it started). With
  `--wait-quiet` and `--attempts` it waits for a quiet machine and repeats an
  experiment that was disturbed; only the last attempt is reported. The
  repetitions also show the noise: when the median and the 75th percentile are
  far apart, something else was running.
- Speedups are reported both against the engine's own single-threaded run and
  against the best single-threaded program (the hand-written loop where one
  exists).
- The queries are called "TPC-H-derived": the data comes from DuckDB's TPC-H
  generator and the query logic is TPC-H's, but nothing here follows the TPC-H
  rules for audited results.

## 8. Questions a reviewer will ask

All numbers below come from [RESULTS.md](../results/ryzen5-3450u/RESULTS.md)
(TPC-H-derived queries, SF 1, warm data unless stated, medians; AMD Ryzen 5
3450U laptop, 4 cores / 8 hardware threads).

**Why columns instead of rows, and batches instead of single rows?**
A query reads only the columns it uses: Q6 touches 4 of lineitem's 16
columns, 168 MB of a 735 MB file. Cold, with the prefetching of section 1,
Q6 reads 177 MB from disk (E7); a row layout would read all 735 MB. Values of one
column are contiguous and of one type, so a filter or a sum is a tight loop
over an array. Batches amortize interpretation: the row-at-a-time engine
executes 1,012 instructions per row on Q1 and the vectorized one 158, so Q1
runs 6.6× faster (931 ms → 141 ms) and Q6 6.1× faster (E1). The batch size
shows both ends of the trade-off (E4): at 16 rows per batch Q1 executes 323
instructions per row and takes 354 ms; from 1,024 to 16,384 rows it takes
131-148 ms with about 158 instructions per row; at 65,536 rows it slows to
219 ms with the same instruction count. Its cycles per row rise from 52-54 to
86 while last-level cache misses per row stay at 0.12-0.14: Q1 computes about
four intermediate vectors per batch, and at 65,536 rows (512 KB each) they no
longer fit in the core's 512 KB L2 cache, so they go to and come back from the
shared L3 cache. (L2 misses are not among the measured counters; this is the
explanation that fits the ones that are.)

**When does pruning fail, and what does sorting change?**
Pruning needs blocks whose min/max exclude the predicate. TPC-H's lineitem is
ordered by `l_orderkey`, so every block spans almost the whole date range and
Q6's one-year predicate prunes 0 of 92 blocks (E5). Sorted by `l_shipdate`,
it reads 15 of 92 blocks and Q6 drops from 58 ms to 8.4 ms (1 thread) or from
19 ms to 3.9 ms (8 threads). Two effects are mixed there: sorting alone,
without pruning, already makes Q6 3.2× faster (58 → 18 ms), because rows that
fail the first predicate come in long runs, so most batches end after the
first comparison and the selection vectors are dense; pruning then skips the
remaining 84% of blocks (18 → 8.4 ms). Pruning fails for predicates the zone
maps cannot express (column-vs-column, arithmetic on columns, NOT), for
predicates that keep most rows (Q1 keeps 98%: one block skipped), and for
columns uncorrelated with the sort order. Block size sets the granularity
(E6): with sorted data, 4,096-row blocks read 15.2% of the rows and
1,048,576-row blocks 35%; per-block overhead makes very small blocks cost
more on unsorted scans (Q1: 148 ms with 4,096-row blocks vs 134 ms with
65,536).

**Where does scaling stop, and why?**
From 1 to 4 threads Q6 scales 3.95× and Q1 3.5× (E2); from 4 to 8 threads
almost nothing is gained (Q6 4.3×, Q1 3.1× at 8). The evidence:

- *Not imbalance:* the slowest worker's busy time is within 4% of the mean in
  every run, because morsels are handed out dynamically.
- *Not locks:* the parallel phase has one atomic `fetch_add` per morsel (367
  per query) and nothing else shared.
- *Memory bandwidth:* a plain read loop gets 5.3 GB/s on one thread and at
  most 6.7 GB/s with more threads (E8): one core nearly saturates this
  laptop's memory. Q1 streams its 264 MB in 44 ms with 4 threads, 6.0 GB/s,
  so more threads cannot read it much faster. At 1 thread Q1 reads only
  1.9 GB/s: it is limited by computation there, by memory from 4 threads on.
- *Physical cores:* the machine has 4 cores with 2 hardware threads each.
  Threads 5-8 share a core with another worker: total cycles per row (summed
  over threads) stay flat up to 4 threads (Q1: 65 → 68) and grow to 112 at
  8 threads while instructions per row stay at 158. The same work takes more
  cycles because two threads share one core and wait for the same memory.
- *No spare CPU:* with 8 workers on 8 logical CPUs, the operating system and
  the desktop take their CPU time from the workers. Q1 is fastest with 6
  threads (42 ms vs 50 ms with 8). The benchmarks record how long their
  threads waited for a CPU, so later runs show this directly.
- *Clock frequency:* on this laptop all-core turbo is lower than single-core
  turbo, so each added thread runs a little slower.
- *Serial steps:* negligible for Q1 and Q6 (merging 4 groups takes
  0.01-0.03 ms), but Q3 merges per-thread tables of up to 11,620 groups and
  finishes its join hash table on one thread: 6.5 ms of its 48 ms at
  8 threads (14%), which caps its speedup by Amdahl's law. A partitioned
  (radix) aggregation with a parallel merge is the fix.

Against the best single-threaded program the picture is less flattering: the
hand-written Q1 loop on 1 thread (48 ms) is as fast as the vectorized engine
on 8 threads (50 ms), and for Q6 8 threads are 1.7× faster than the
hand-written loop.

**When would you compile instead of vectorize?**
The hand-written loops are what a query compiler (HyPer, Umbra) would emit:
one fused loop, values in registers, no intermediate vectors. They run Q1 3.0×
and Q6 2.1× faster than the vectorized engine on 1 thread, with 42 instead of
158 instructions per row for Q1 (E1). The gap is largest for
computation-heavy queries with many expressions and aggregates (Q1); it
shrinks when the query is limited by memory or by data-dependent work such as
hash-table probes (Q3), where both approaches wait for the same cache misses.
Compilation costs compile time per query (milliseconds to hundreds of
milliseconds with LLVM), is harder to debug and profile, and needs a code
generator. Vectorization is the better default for short ad-hoc queries and a
small team; compilation pays off for long-running, compute-bound queries.
Many systems mix the two.

**Why is DuckDB faster on some queries, and why not on others?**
Run back to back on the same data (E9), DuckDB is 1.6× faster on Q3 and 1.24×
on Q6 with 1 thread, graupel is 1.4× faster on Q1, and with 8 threads they
are within 10% on all three. DuckDB's own profile (`EXPLAIN ANALYZE`, in
`results/ryzen5-3450u/duckdb_profile.txt`) shows why:

- *Q3:* DuckDB pushes a filter built from the join's build side
  (`l_orderkey IN PRF(o_orderkey)` in its plan) into the lineitem scan, so
  only 30,519 lineitem rows reach its hash join. graupel probes all 3,241,776
  rows that pass the date filter, each a random access into a hash table
  larger than the L2 cache (Q3 has about five times the last-level cache misses per
  row of Q6). This sideways information passing is the next optimization
  for graupel's joins.
- *Q1:* DuckDB stores the columns bit-packed and dictionary-compressed and
  decodes them in its scan (90 ms of 217 ms), then aggregates (80 ms).
  graupel reads plain integers and its whole query takes 136-165 ms in the different runs. With
  8 threads graupel reaches the memory limit, the bytes that compression
  saves start to count, and both take 52 ms.
- *Q6:* DuckDB evaluates the filters inside its scan, which returns only the
  114,160 qualifying rows. graupel's hand-written Q6 loop is faster than
  both, so the gap is in how graupel's filter operators are interpreted, not
  in memory.

Compression is a trade-off: it saves memory bandwidth and costs CPU to
decode. It pays when a query is limited by memory (many threads, or reads
from storage) and not when it is limited by computation (Q1 on 1 thread).

**How do you know the results are correct?** See section 6: a reference
interpreter, a second engine, random queries with random execution
parameters, DuckDB with its published TPC-H answers, sanitizers, and checks of
every benchmark repetition.

**What changes with S3 and several nodes?**
- *Storage:* S3 has high latency (tens of ms per request) and per-request
  cost, but high aggregate bandwidth with many parallel requests. The reader
  must fetch large ranges (whole column chunks), many in parallel and ahead of
  time, which is the cold-scan prefetching here (E7) taken further: an
  asynchronous I/O layer with a memory budget instead of `mmap` and page
  faults. The footer and zone maps become a metadata service, so pruning
  happens before any data request; this is where pruning pays most, because a
  skipped block is a skipped request.
- *Caching:* local SSD and memory caches of hot column chunks, because
  re-reading S3 is slow and costs money.
- *Compression* matters more: bytes over the network are the bottleneck.
- *Several nodes:* morsels become splits assigned to nodes; partial
  aggregates are merged across the network (Q1's four groups are trivial,
  high-cardinality GROUP BY needs a hash-partitioned shuffle); joins need
  either a broadcast of the small side (Q3's filtered customers and orders) or
  a shuffle of both sides by key. Stragglers and failures need re-assignment of
  splits, which morsels already make natural on one node.
