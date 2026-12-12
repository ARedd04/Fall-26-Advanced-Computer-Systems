SMOKE-TEST DATA - NOT FOR CONCLUSIONS.
Produced by `run_all.ps1 -Quick` (1 run, 3 trials, P0 = 1024 x 1024 x 128) during development on
2026-12-11 while three other benchmark suites were running on the same machine. It exists only to
show the file formats and that the pipeline runs end to end. The final measurements go to
data\raw\ (run_all.ps1 without -Quick), data\processed\ and plots\ (plots\make_plots.py).
Regenerate these smoke plots with:
  py -3.12 plots\make_plots.py --data data\smoke\raw --plots data\smoke\plots --processed data\smoke\processed
