# amm runbook

Owner: junhuabrave. Paged through junhuabrave-oncall. Tier 2.

## Objective

99.5% good over 28 days, measured as `amm_ready_seconds_total / amm_session_seconds_total`.

## First five minutes

1. Did a new version go out? The releases page lists each one with its checks.
2. If it did, go back first and find the cause later: start the previous release's package.
3. Check upstream services: none declared.

## Alerts

| Alert | Meaning | First action |
|---|---|---|
| BudgetFastBurn | 2% of the monthly budget is going each hour | Stop, go back a version |
| BudgetSlowBurn | 5% of the monthly budget is going each 6 hours | Investigate now |
| BudgetLeak | The budget will run out this month | Fix in working hours |
| TelemetryStopped | No new measurements | Check the process, then the metrics file |

## Team notes

- Health metrics: `data/live/amm.prom`. Look at `amm_up`, then `amm_book_age_seconds`, then `amm_pretrade_refusals_total`.
- Stop trading at once: `touch data/live/KILL`. The engine cancels everything it has resting.
- The kill file outlasts the session. `scripts/live_gateway.sh` clears it at the next start.
- `feeds/reconcile.py` cancels at the venue itself, so it still works if the engine hangs.
- Nothing here reaches a real market unless `--mainnet` and `AMM_ALLOW_MAINNET` are both set.
