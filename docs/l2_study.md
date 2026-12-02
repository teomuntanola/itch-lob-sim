# L2-only queue position study

**Question.** Most people do not have order-by-order data, only the size of each price level (L2).
How well can a hypothetical order's queue position and fill probability be estimated from L2 alone,
compared with the exact answer that NASDAQ ITCH gives?

## Method

- Same ITCH 5.0 replay as the [queue position study](../README.md), same hypothetical orders:
  100 shares, one per side every 1 s at the best bid/ask, scored over 300 s.
- The **exact** model is the queue-aware tracker (order-by-order, FIFO with replace = priority lost).
- Three **L2 estimators** only see level sizes and trades (`include/itch/l2_est.hpp`):
  trades consume the front of the queue; every other net decrease of the level is a cancel of unknown position,
  and the estimators differ in where they put it:
  - `cancels-behind`: every cancel was behind you (you never move up)
  - `cancels-ahead`: every cancel was ahead of you
  - `proportional`: cancels are split in proportion to `ahead / level size`
- The estimators can see every event, or only a snapshot every `--l2-ms` milliseconds.
- Days: 30 Jan 2019, 30 Jul 2019 and 30 Jan 2020. Stocks: MSFT, SPY, AAPL, AMZN. Window 09:35-15:55.

Run it:

```
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/l2_study --symbol MSFT --l2-ms 100 /path/to/01302019.NASDAQ_ITCH50
```

## Results

### 1. Aggregate fill rate: recoverable at 100 ms

Share of orders filled within 10 s (L2 sampled every 100 ms):

| Day | Stock | Exact | proportional | cancels-behind | cancels-ahead |
|---|---|---:|---:|---:|---:|
| 30 Jan 2019 | MSFT | 53.9 % | 52.6 % | 45.2 % | 55.3 % |
| 30 Jan 2019 | SPY  | 67.8 % | 65.6 % | 58.7 % | 67.9 % |
| 30 Jan 2019 | AAPL | 62.0 % | 62.0 % | 58.6 % | 63.3 % |
| 30 Jan 2019 | AMZN | 33.9 % | 33.8 % | 33.6 % | 33.9 % |
| 30 Jul 2019 | MSFT | 38.5 % | 38.3 % | 30.0 % | 42.2 % |
| 30 Jul 2019 | SPY  | 49.1 % | 48.0 % | 37.5 % | 51.5 % |
| 30 Jul 2019 | AAPL | 51.8 % | 51.4 % | 45.9 % | 53.7 % |
| 30 Jul 2019 | AMZN | 28.6 % | 28.4 % | 28.2 % | 28.5 % |
| 30 Jan 2020 | MSFT | 61.1 % | 60.4 % | 56.9 % | 61.9 % |
| 30 Jan 2020 | SPY  | 64.0 % | 63.2 % | 56.9 % | 64.9 % |
| 30 Jan 2020 | AAPL | 53.9 % | 53.8 % | 51.9 % | 55.0 % |
| 30 Jan 2020 | AMZN | 27.8 % | 27.7 % | 27.6 % | 27.8 % |

`proportional` is within 2.2 points of exact in all twelve cases. `cancels-behind` is 4-12 points too low on MSFT and SPY,
`cancels-ahead` up to 3.7 points too high.

At 1 s (same setup) `proportional` is within 3.3 points of exact in absolute terms:

| Day | MSFT | SPY | AAPL | AMZN |
|---|---|---|---|---|
| 30 Jan 2019, exact / proportional | 9.2 / 7.6 | 18.6 / 15.3 | 15.6 / 14.8 | 5.9 / 5.9 |
| 30 Jul 2019, exact / proportional | 4.0 / 3.3 | 6.9 / 5.3 | 8.7 / 7.6 | 4.7 / 4.7 |
| 30 Jan 2020, exact / proportional | 14.1 / 12.9 | 15.5 / 13.5 | 10.9 / 10.6 | 4.3 / 4.3 |

### 2. Snapshots cost accuracy (MSFT, 30 Jan 2019, 10 s fill rate, `proportional`)

| L2 view | Fill rate (exact: 53.9 %) |
|---|---:|
| every event | 55.1 % |
| snapshot every 100 ms | 52.6 % |
| snapshot every 1000 ms | 48.9 % |

### 3. Per order the position estimate is noisy

On MSFT (30 Jan 2019, 100 ms) only 53 % of waiting orders are within 100 shares of their true position after 10 s
and 57 % after 30 s (`proportional`). The exact number of shares ahead has a median of 200 at 10 s.

### 4. The size of the level ranks fills better than the exact queue position

AUC of "which waiting orders fill in the next 10 s" (0.5 = random, 1.0 = perfect), at 10 s after joining:

| Day | Stock | Exact position | proportional | Level size | Never update ("at join") |
|---|---|---:|---:|---:|---:|
| 30 Jan 2019 | MSFT | 0.562 | 0.606 | 0.619 | 0.539 |
| 30 Jan 2019 | SPY  | 0.537 | 0.606 | 0.693 | 0.511 |
| 30 Jan 2019 | AAPL | 0.532 | 0.609 | 0.665 | 0.512 |
| 30 Jan 2019 | AMZN | 0.559 | 0.556 | 0.574 | 0.504 |
| 30 Jul 2019 | MSFT | 0.611 | 0.660 | 0.708 | 0.535 |
| 30 Jul 2019 | SPY  | 0.622 | 0.655 | 0.702 | 0.538 |
| 30 Jul 2019 | AAPL | 0.564 | 0.619 | 0.658 | 0.516 |
| 30 Jul 2019 | AMZN | 0.541 | 0.543 | 0.541 | 0.518 |
| 30 Jan 2020 | MSFT | 0.531 | 0.598 | 0.622 | 0.509 |
| 30 Jan 2020 | SPY  | 0.580 | 0.627 | 0.684 | 0.500 |
| 30 Jan 2020 | AAPL | 0.533 | 0.576 | 0.647 | 0.509 |
| 30 Jan 2020 | AMZN | 0.543 | 0.537 | 0.559 | 0.500 |

The level size beats the exact position in all nine MSFT/SPY/AAPL cases. Inside groups of orders with the same exact
position the level size still ranks fills (30 Jan 2019, MSFT/SPY/AAPL, at 10 s: AUC 0.57-0.72; control in `tools/l2_study.cpp`), and
`proportional` also carries information beyond the position, which suggests it partly encodes level size / activity.
**Why** this happens has not been tested.

Shares ahead when joining (median): MSFT 569 / 500, SPY 521 / 1000, AAPL 242 / 245, AMZN 50 / 75 (30 Jan 2019 / 30 Jul 2019). On 30 Jan 2020: MSFT 200, SPY 604, AAPL 100, AMZN 10.
With shallow queues (AMZN) none of the estimators makes a difference.

![Fill-rate error of each estimator](l2_fill_error.png)
![Level size vs exact position as a fill predictor](l2_ranking_auc.png)

## Caveats

- Hypothetical orders; no adverse selection or market impact, so nothing here says whether the fills are profitable.
- Three days and four stocks. The L2 view is simulated from ITCH, not a vendor feed.
- Only orders still waiting at each checkpoint are scored (survivors).
- Out-of-priority executions exist in the data and are credited as in the queue-position study;
  the strict-FIFO option moves the exact model by at most 1.2 points there.
- AUC values of 0.55-0.71 are a moderate signal, not a strong predictor.

## Not done yet

Entry latency, a breakdown of the position error by size drops without trades (cancels), markout, more days, a live feed.
