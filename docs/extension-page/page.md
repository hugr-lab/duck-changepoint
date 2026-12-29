---
description: Change point detection in SQL: find when the level, variance or rate of a time series changed, in stored data or as it arrives.
license: MIT
docs: https://github.com/hugr-lab/duck-changepoint/blob/v0.2.0/README.md
---

## Find when a series changed

A sensor drifts after maintenance, a conversion rate drops after a release, a river carries less water than before. cpt
finds the points where a series starts to behave differently, inside the query that already reads the data.

![Annual flow of the Nile from 1871 to 1970, with the change after 1898](images/nile.png "The flow of the Nile at Aswan falls after 1898. The series is divided by its noise, 169.")

### Many series in one query

```sql
-- where each segment ends, per sensor
SELECT sensor_id,
  cpt_pelt(list(value ORDER BY ts), 'l2') AS ends
FROM readings
GROUP BY sensor_id;
-- 1 | [600, 1440]   one change, after row 600
-- 2 | [1440]        no change
```

### Alarms, as a detector gives them

```sql
SELECT sensor_id, unnest(
  cpt_online(list(value ORDER BY ts)),
  recursive := true)
FROM readings
GROUP BY sensor_id;
-- sensor 1: change_at 600, detected_at 603
```

---

### From positions to dates and means

```sql
WITH s AS (
  SELECT list(year ORDER BY year) AS years, list(flow / 169 ORDER BY year) AS xs
  FROM nile
)
SELECT years[seg.start] AS first_year, years[seg."end"] AS last_year,
       round(seg.mean * 169) AS mean_flow
FROM (SELECT years, unnest(cpt_segment_stats(xs, cpt_pelt(xs, 'l2'))) AS seg FROM s);
-- 1871 | 1898 | 1098
-- 1899 | 1970 |  850
```

### Long series with few changes

```sql
SELECT cpt_fpop(list(value ORDER BY ts), 'l2') FROM readings WHERE sensor_id = 1;
```

`cpt_fpop` finds the best segmentation where `cpt_pelt` slows down. On 100,000 points with three changes it took
0.006 s; `cpt_pelt` needed 2 s, and its default work limit turned off.

## What you get

- **Four kinds of change.** The mean (`l2`), mean and variance together (`normal`), the rate of counts (`poisson`) and
  the median, which outliers move less (`l1`).
- **The exact optimum.** `cpt_pelt` finds the best segmentation for a penalty, also with a minimum segment length. The
  results are checked against ruptures and R's changepoint.
- **Fast on long series.** `cpt_fpop` works for the mean (`l2`) and counts (`poisson`), without a minimum segment length.
  It usually returns the result of `cpt_pelt`; extreme outliers can make the two differ.
- **A known number of changes.** `cpt_dynp` finds the best split into exactly that many, `cpt_binseg` a fast
  approximate one.
- **Help with the penalty.** BIC, MBIC and AIC by name, or `cpt_crops` for every segmentation over a range of penalties.
- **Streams.** `cpt_online_update` takes a detector and a batch of new points, and returns the next detector and the
  alarms.
- **Fast enough for SQL.** A million points with a change every 600 take about half a second with `cpt_pelt` and
  `l2`, on an Apple M4 Max.

## Watch data as it arrives

A detector is a small value, a few hundred bytes here, that you keep in a table. It learns the normal level from its first
100 points. How the points are split into batches does not change the alarms.

```sql
CREATE TABLE detector AS
  SELECT DISTINCT sensor_id, cpt_online_new() AS state FROM readings;

-- for every batch of new readings
CREATE OR REPLACE TEMP TABLE step AS
  SELECT sensor_id, cpt_online_update(any_value(state), list(value ORDER BY ts)) AS r
  FROM new_readings JOIN detector USING (sensor_id)
  GROUP BY sensor_id;
SELECT sensor_id, unnest(r.alarms, recursive := true) FROM step;
UPDATE detector SET state = r.state
  FROM step WHERE detector.sensor_id = step.sensor_id;
```

Something has to run these statements for each batch: your application or a scheduled job. The threshold trades
false alarms against delay: [how to choose it](https://github.com/hugr-lab/duck-changepoint/blob/v0.2.0/docs/online.md).

## Good to know

- With `l2`, the named penalties expect noise with a standard deviation of about 1. Divide the series by its noise, as in
  the Nile example, or pass your own penalty. Otherwise you get too many changes or too few.
- Results are the last row of each segment, counted from 1, and the final one is the length of the series. A `NULL` or
  `NaN` inside a series is an error.
- `cpt_pelt` gets slow on a long series with few changes. By default a call stops with an error after about two
  seconds of work on one series; `cpt_max_evaluations` sets that limit. There, `cpt_fpop`
  and the approximate `cpt_binseg` answer in milliseconds.
- Do not create an index over a `cpt_*` expression. A `DELETE` or `UPDATE` that reaches the work limit then makes the
  database unusable [until it is opened again](https://github.com/hugr-lab/duck-changepoint/issues/37). Store the result
  in a column.
- The online detector watches the mean of one series. Seasonal data raises false alarms: remove the season first.
