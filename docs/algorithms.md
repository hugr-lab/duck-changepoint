# Algorithms

All algorithms live in `src/core/algo.c` and use costs only through `cpt_cost`. A segmentation is
returned as segment ends in the half-open convention, which are the 1-based inclusive ends.
`m = max(min_size, cost.min_len)` is the effective minimum segment length.

## PELT (`cpt_pelt`)

Killick, Fearnhead & Eckley (2012). F(t) is the optimal penalised cost of x₁..x_t:

    F(0) = −β
    F(t) = min over s in R_t of F(s) + C(s, t) + β

- **Candidates.** At step t the only new admissible last change is s = t − m. Earlier ones are already
  in R, and later ones would leave a segment shorter than m. s is added only if F(s) is finite, that
  is, if x₁..x_s can be segmented at all.
- **Pruning with a minimum segment length.** If F(s) + C(s, t) + K > F(t), then for every t′ ≥ t + m,
  F(t) + C(t, t′) + β < F(s) + C(s, t′) + β, so s can never be the argmin again. For t < t′ < t + m the
  option "last change at t" does not exist, and nothing can be concluded. cpt therefore marks s with
  `dead_from = t + m` and keeps evaluating it until then. When m = 1 this is the usual immediate
  pruning. ruptures and changepoint prune immediately whatever m is, and can return a sub-optimal
  segmentation; `test/python/check_optimality.py` and `test/c/test_core.c` compare cpt against
  unpruned Optimal Partitioning to guard this.
- **Memory.** F, prev, R, dead_from and a value buffer: five arrays of n + 1, allocated once per call.
- **Ties.** The first (smallest) s with the strictly lowest value wins, as in ruptures.
- **Complexity.** O(n) expected when the number of change points grows linearly with n, and O(n²) in
  the worst case.

### Long series with few change points

Inside a long homogeneous segment that started at τ, PELT keeps every candidate τ < s < t. With
both F(s) and F(t) ending their last segment at τ,

    F(s) + C(s, t) − F(t) = C(τ, s) + C(s, t) − C(τ, t) ≤ 0,

so the pruning test F(s) + C(s, t) + K > F(t) never holds for them, although each of them is about β
worse than τ for good. The work grows as O(n²): on 1e5 points with 3 changes, l2 PELT does about
1e9 evaluations (2.2 s) and l1 PELT 2.9e8 (5 s, each evaluation O(log n)).

**Bounding the rest of the series does not help.** A rule that is exact and keeps the results
identical can prune s when F(s) + C(s, t) + β + LB(t) > UB, where UB is the cost of any segmentation and
LB(t) a lower bound on the optimal penalised cost of x[t..n). One such bound, for l2 and l1 (costs
that are never negative and superadditive), splits x[t..n) into blocks and sums min(C(block), β). It
loses about one variance unit per block, and blocks cannot usefully be longer than about β points.
So the gap grows like (n − t)/β, while pruning needs it below about β. Measured with the best
possible UB (the optimum itself) and the best of block sizes 2 to 4096: 99.6% of the evaluations
remain for l2 (1e5 points, 3 changes) and 98.3% for l1, with identical results. The rule only bites in
the last ~β² steps.

**Functional pruning is a separate function.** FPOP (Maidstone, Hocking, Rigaill & Fearnhead 2017)
keeps, for each candidate, the range of segment means for which it is optimal, and drops it once that
range is empty. With few changes that makes the search about O(n log n). `cpt_pelt` does not switch to
it; `cpt_fpop` (below) is FPOP for l2 and poisson, with PELT's cost evaluations, so it usually returns
PELT's segmentation.

**What to use instead.**

- `cpt_binseg` is O(n log n) for balanced splits, whatever the number of changes (16 ms for l2 and
  0.4 s for l1 on 1e6 points with 3 changes). Very unbalanced splits, such as one point split off at a
  time, cost O(n²) (see Binary segmentation below). It is greedy: each split is the best one given the earlier ones, so it can
  miss the optimum when changes are close together or partly cancel. With a known number of changes,
  `cpt_binseg(xs, cost, n_bkps)` is the usual choice.
- For an optimal answer, cpt_pelt's run time is O(n²) evaluations, bounded by `cpt_max_evaluations`
  (see the README): about 2 s for l2 and 5 s for l1 on 1e5 points with 3 changes, and roughly 100 times that at
  1e6.

## FPOP (`cpt_fpop`)

Optimal partitioning with min_size 1, the recursion of PELT above, with functional pruning. Fixing the
last segment's parameter μ (its mean for l2, its rate for poisson), candidate s costs at step t

    q_s(μ) = F(s) + β + C_μ(s, t),

and F(t) + β is the minimum of all q_s over μ. Every q_s gains the same C_μ(t, t + 1) at the next step,
so the order of the candidates at each μ never changes: only the new candidate t, constant at
F(t) + β, enters. The line of μ is kept as pieces, each owned by the candidate that is smallest there.
At step t each piece shrinks to where its owner stays at or below F(t) + β, the cost's *level set*

    { μ : C_μ(s, t) − C(s, t) ≤ F(t) − F(s) − C(s, t) },

and the rest goes to t. A candidate that owns no piece is smaller nowhere, and never wins again.

- **PELT's values.** F(t) is still the minimum over the live candidates of F(s) + C(s, t) + β,
  with the prefix-sum costs PELT uses, the first smallest winning. The level sets only decide which
  candidates stay live. The slack F(t) − F(s) − C(s, t) is PELT's pruning test, so FPOP keeps a
  subset of PELT's candidates, and the winner at t is smallest at its own mean at every earlier step,
  so in exact arithmetic it is always kept. `test_core` checks that FPOP returns PELT's segmentation, also on integer series full of
  ties, and the penalised cost of unpruned Optimal Partitioning.
- **Exact ties.** When two candidates are equal at one μ, the piece holding it goes to one of them. At
  penalty 0 inside a constant run, every split is free and many segmentations are optimal; PELT's
  choice then falls to rounding noise in the costs, and FPOP may return another optimum.
- **Rounding on badly scaled series.** The costs come from prefix sums, and C = S2 − S1² / len cancels:
  with values spanning many orders of magnitude (an outlier near 1e9 among values near 1), a segment's
  cost keeps few correct digits. The level sets are computed from those costs, and the widening only
  covers rounding of the mean and radius, so FPOP can drop the candidate PELT picks. On
  `[2,0,3,-3,2,2,1,999999999,-3,3,2,2,2,-1,-3,-2,3,0,-3,-3,-1,-1,-2,2,0,0,-1,-1,1,-3,1]` with BIC, PELT
  returns `[3,4,7,8,31]` and FPOP `[3,4,7,8,12,31]`, dropping candidate 8 at t = 12. Neither is then
  reliably optimal: both work with the same rounded costs.
- **Level sets.** l2: C_μ − C = len (μ − mean)², an interval around the mean. poisson: with u = λ / mean,
  C_λ − C = 2 S (u − 1 − ln u), whose two roots Newton's method approaches from outside the set. Both
  are widened by a few ulps, so that rounding never narrows a set and prunes a candidate that could
  still win.
- **Costs and penalties.** Only costs with one parameter and a convex C_μ have such level sets (l2,
  poisson); `normal` has two parameters and l1's are piecewise. MBIC adds ln(t − s), which differs
  between candidates, so the order at each μ would change; it is refused.
- **Work.** One evaluation and one level set per live candidate and step, and one unit per piece: on
  1e5 points with 3 changes about 2e6 units against PELT's 1.2e9. It is not always faster: on a
  noise-free l2 ramp of 1e5 points (193 segments) it took 0.76 s against PELT's 0.34 s, while on the
  same ramps with noise it was faster.

## Binary segmentation (`cpt_binseg`)

Starting from the whole series, take the segment whose best single split has the largest gain
C(a, b) − C(a, s) − C(s, b), and split it. Stop after `n_bkps` splits or when the best gain is not
larger than the penalty, whichever was requested.

Each segment caches its best split, so a split rescans only the two new halves. That is O(n log n)
cost evaluations for balanced splits, and O(n²) when splits peel off one point at a time. The splittable
segments sit in a max-heap ordered by gain, then by start, so picking the next split costs O(log K) for
K segments; segments are appended rather than kept in position order, and the ends are sorted once at
the end. Ties go to the smallest s and the leftmost segment, matching ruptures' `Binseg` with `jump=1`.
The search is approximate: it may miss the optimum, and it may run out of admissible splits before
reaching `n_bkps`.

## Dynamic programming (`cpt_dynp`)

The segment neighbourhood recursion:

    D₁(t) = C(0, t)
    D_k(t) = min over s of D_{k−1}(s) + C(s, t),   s ∈ [(k − 1) m, t − m]

t is restricted so that the remaining segments still fit. Time is O(K n²) and memory is
O(K n) for the argmin table plus two rows. The result is the exact optimum for K = n_bkps + 1
segments.

## CROPS (`cpt_crops`)

Haynes, Eckley & Fearnhead (2017). Each optimal segmentation gives a line Q + m·β in β, where Q is
the unpenalised cost and m the number of change points. The optimal value over β is the lower
envelope of these lines.

1. Run PELT at β_min and β_max.
2. For an interval [β₀, β₁] whose segmentations have m₀ > m₁ + 1 change points, run PELT where their
   lines meet: β_int = (Q₁ − Q₀)/(m₀ − m₁).
3. If the result has m₀ or m₁ change points, the two lines meet on the envelope and there is nothing
   in between. Otherwise recurse on [β₀, β_int] and [β_int, β₁].

Optimal segmentations with the same number of change points have the same Q, so results are
de-duplicated by count. Each entry keeps the smallest β at which PELT returned it.
CROPS depends on PELT being exact. Before the min_size fix above, sub-optimal PELT answers made
CROPS skip parts of the envelope with the `normal` cost (where m ≥ 2).

**Shared sweeps.** The search is depth first. An interval's β_int depends only on the interval and the
costs of its two segmentations, which never change, so when the search needs a PELT result, the runs
of the next intervals on its stack are known too. In practice these are the two halves just pushed:
every older interval was run in an earlier sweep, and the next ones depend on these two results. For
costs with a batch form (`l1`), those two runs go through one sweep over t (`pelt_many`). At each step
the union of their candidates is evaluated once, since C(s, t) does not depend on β and runs at
nearby penalties keep nearly the same candidates. Each run then admits, evaluates, charges and prunes
as a single PELT run, and the search uses the results in its own order. Runs, results and entries are
the same as before (`test_core` compares them bit for bit with the sequential search). An `l2`
evaluation is cheaper than building the union, so `l2`, `normal` and `poisson` keep one run at a time.
