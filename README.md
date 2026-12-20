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

## Read limits and eligibility

* `laplace_forward` caches individual word postings up to the fan. When
  all applicable caches overflow, the index probes the full intersection.
  A cache miss cannot stand in for a measured count. The attestation test
  compares cached, uncached and one-entry reads with two distinct witnesses.
* A packed run is counted at its original multiplicity. Endpoint-only readers
  decode the first, second and last occurrences without a fixed prefix.
  Full curves, facet vertices and predecessor chains use actual lengths.
  SQL column overflow and PostgreSQL value limits are errors.
* Mask browsing retains the best `offset + limit` qualified entries in
  each merge. Once that many entries precede an item in the final order,
  later postings cannot lift it into the page. Counting continues to the end.
  For an already ordered standings stream, the page is complete when enough
  eligible rows have been seen. Batch sizes affect metadata I/O only.
* The taxonomy reader finishes a whole breadth-first level before choosing
  the remaining requested nodes. It stops at the requested depth, a full
  output, or exhaustion of distinct children. The root occupies one row.
* The response field's keep count is per occurrence and route. Language
  eligibility, previous claims, echo exclusion and duplicate checks precede
  counting. Later rounds merge origins before expanding a distinct target.
  The request defines the rounds and visible field. An absent candidate in
  such a field cannot establish that the underlying substrate lacks a path.
* Walk traces and converse beams have their own breadth and depth semantics.
  They describe a restricted graph and do not provide the least-cost
  guarantee of `laplace_pull`. A trace row limit applies to final ordering.
  Display label lengths do not limit the number of IDs or witnesses read.
