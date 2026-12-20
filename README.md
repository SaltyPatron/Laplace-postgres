# Laplace-postgres

Documentation: [Laplace-Wiki — Schema & SQL Reference](https://github.com/SaltyPatron/Laplace-Wiki/blob/main/Reference/Schema.md).

## Rated pull

`laplace_pull` minimizes the sum of `lp_cost(standing, k, per_hop)` over
qualified triples. Middle filters, refusals and witness scope apply before
ranking. Costs use the caller's deviation weight and a nonnegative hop tax.

* A positive `fan` is the initial number of ranked edges opened at once.
  Both directions share that ordering. A page reads one more edge to obtain
  an exact lower bound on the unseen suffix. The queue revisits that suffix
  before settling an equally expensive or more expensive route. Doubling the
  next prefix reduces repeat scans. It never restricts reachability. The
  `hub` column reports observed overflow, so it can change with page size.
  Zero fan requests seeds only.
* `hops` defines the longest admissible proof. This changes which questions
  the operator answers. Absence within that depth says nothing about longer
  chains. For a fixed endpoint, an earlier path dominates a later one only
  if it cost no more and consumed no more hops. A shorter arrival retains its
  own predecessor chain even when the cheaper arrival has already been shown.
* `nodes` requests the first distinct results in cost order, including seeds.
  With unresolved goals and pending work, running out of rows raises SQLSTATE
  `54000`. Zero rows explicitly requests an empty set. Costs, hop counts,
  entity IDs and claim IDs resolve ties independently of physical scan order.
* The 64 slots in the C page reader only group equal-bound probes. Pending
  probes remain in the queue. The GIN reader merges each window's best prefix
  using the same ordering. A discarded edge has at least that many qualified
  edges ahead of it in its own window, hence also in the complete set.

[Walk regression](tests/sql/walks.sql) checks witness isolation, a winning
edge beyond the initial page, a shorter but more expensive intermediate path,
and minimum costs against independent enumeration of all simple paths.
