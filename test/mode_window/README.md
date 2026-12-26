# mode_window — GPU-free test for `window_timeout` + `window_end_trigger`

Exercises the **domain-agnostic** core of the tracing-window feature (the
control-thread wall-clock timer and the `all` count-policy gate) via OpenMP/OMPT,
so it runs on any node — **no GPU, no flux, no LTTng session** required. The
auto-trigger logic runs off per-region trace counters regardless of any trace
sink, so the test asserts on PInsight's stderr control messages.

```bash
./window_all_test.sh          # builds mode_test.c ($CLANG -fopenmp, default clang-22) and runs 17 cases
# env: PINSIGHT_LIB=<…/build_omp/libpinsight.so>  OMP_LIB=<…/libomp.so>
```

Cases: `first` fires on the fast region (early) vs `all` waits for the slow region
(late); `window_timeout` standalone; `window_timeout` as the `all` never-fires
backstop; count-wins-the-race → timer no-ops (regression for the cross-config
arbiter fix, see `doc/mode_after_timeout_design.md` §10); the `all`-without-
timeout startup warning; a domain that is OFF stays OFF at a window end, also
with a `window_timeout` (T7, T8: MPI, so a library without MPI leaves them
out); and a reload keeps the mode a window end action set (T9).

The reload rules: after the window, an unchanged file is ignored (T10) and a
changed one starts a second, full window (T11); during the window, a changed
file ends it without its action and starts a new one, with a higher limit
(T12) and with a limit below the count reached (T13); cyclic INTROSPECT whose
script signals with the file unchanged (T14) and changed (T15); a resume mode
STANDBY that holds when the script changes the file (T16); a start in STANDBY
by the environment, switched on by `touch` and a signal (T17).

The HIP end-to-end counterpart (needs an MI300A node) is
`test/rocm/window_timeout_test.sh` (`make window`).
