### Long series with few changes

`cpt_fpop` finds the best segmentation where `cpt_pelt` slows down. On 100,000 points with three changes it took
0.006 s; `cpt_pelt` needed 2 s, and its default work limit turned off.

```sql
SELECT cpt_fpop(list(value ORDER BY ts), 'l2')
FROM readings;
```

- **When to use it.** For the mean (`l2`) and counts (`poisson`), without a minimum segment length. It usually returns
  the result of `cpt_pelt`; extreme outliers can make the two differ.
- **Faster medians.** The `l1` cost takes 21 to 45% less time, depending on the function.
- **Binary segmentation with many segments.** `cpt_binseg` no longer slows down when a low penalty gives thousands of them.
- **Safer with indexes.** An interrupted or closed connection no longer affects another connection's writes to a table
  with an index over a `cpt_*` expression. The work limit there is still a risk, see below.
