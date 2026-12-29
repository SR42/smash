# Paper measurements from December 2026

These drivers produced the paper's December 2026 results. CI does not run them.
Data files are in the paper repository under `paper/data/`.

| Paper result | Driver |
|---|---|
| Data stores with and without replacing malloc; ablations; macOS with 16 KiB pages | `bench_app_contrast.py` (`strdup_shim.c`, `build_mongod_system.sh`) |
| Server under load: glibc, jemalloc, compression only, full smash | `bench_malloc_contrast.py`, `kv_load.c` |
| Object size: segregation and zeroing, rust-analyzer | `object_size/` |
| Placement of new objects away from cold pages | `cold_pages/run.py --workloads hole,redis --configs glibc,smash,anypage` |
| Shorter cold timeout on interactive programs (not in the paper) | `cold_pages/run.py --workloads notebook,clangd --configs glibc,smash,2s` |

`proc_mem.py` reads a process's memory and CPU: RSS on Linux, `phys_footprint`
on macOS. The two are not comparable: `phys_footprint` leaves out file-backed
pages.

## Notes

- `SMASH_COOLING_CLOSE_TICKS=0` does not ablate placement. Build with
  `-DSMASH_ABLATION_PLACE_ANY_PAGE=ON` and pass that library as `--anypage`.
- memcached touches all its data about a minute after it starts. Keep
  `--serve` at 20 s or more, or that scan dominates the serving average.
- `object_size/ra.py` and `sweep.py` expect the directory layout named in their
  docstrings. The `sites-smash` configuration of `ra.py` also needs a libsmash
  patched to route by `sitecheck_ra` (see `sitecheck.c`); the patch is not here.
- The Linux drivers pin CPUs with `taskset`; use a machine that is otherwise idle.
