# Laplace-postgres

Documentation: [Laplace-Wiki — Schema & SQL Reference](https://github.com/SaltyPatron/Laplace-Wiki/blob/main/Reference/Schema.md).

## Rated pull

`laplace_pull` minimizes the sum of `lp_cost(standing, k, per_hop)` over
qualified triples. Middle filters, refusals and witness scope apply before
ranking. Costs use the caller's deviation weight and a nonnegative hop tax.

* A positive `fan` admits that many qualified strands per expanded ID,
  across both endpoints together. Rank by crossing cost at the requested
  deviation weight, then by claim ID. This implements top standing in the
  requested graph. An extra qualified edge sets `hub` on the expanded
  vertex. The admitted edges still cross. A zero fan returns seeds only.
  Use `fan => NULL` to search every admissible strand through the hop
  horizon. A local standing cannot prove anything about the downstream
  cost of a discarded route. A finite fan can change a multi-hop answer.
* `hops` defines the longest admissible proof. This changes which questions
  the operator answers. Absence within that depth says nothing about longer
  chains. For a fixed endpoint, an earlier path dominates a later one only
  if it cost no more and consumed no more hops. A shorter arrival retains its
  own predecessor chain even when the cheaper arrival has already been shown.
* `nodes` requests the first distinct results in cost order, including seeds.
  With unresolved goals and pending work, running out of rows raises SQLSTATE
  `54000`. Zero rows explicitly requests an empty set. Costs, hop counts,
  entity IDs and claim IDs resolve ties independently of physical scan order.
* Fetch size is separate. The initial page fits the requested output and
  the PostgreSQL transfer window. Repeated peers and alternate paths can
  require additional pages. One lookahead gives the cost of the first
  unread strand. Nonnegative costs make this a lower bound on every route
  through the rest of the page. The heap opens it before settling an equal
  or more expensive path. Equal-bound probes share an indexed scan up to
  the transfer window. All deferred work stays in the heap.
  The GIN reader merges each window's best prefix in that same order.
  A discarded edge has at least that many qualified edges ahead of it in
  its own window, hence also in the complete set.

[Walk regression](tests/sql/walks.sql) checks witness isolation, a winning
edge beyond the initial page, a shorter but more expensive intermediate path,
and minimum costs against exhaustive simple paths in both the requested
strand set and the unrestricted graph.

## Explore graph

`laplace_graph_walk` returns the induced edges of a requested display
graph. Hops count graph edges. Fanout counts new distinct vertices per
parent, and max_nodes counts all vertices including the root. A tree of
width F and depth H has at most 1 + F + ... + F^H vertices. Shared children
only decrease this bound. An explicit smaller max_nodes requests a partial
view. The truncated column reports omitted eligible vertices.

Qualify by family, witness count and tier before admission. Records in
storage wrappers are visited by identity until exhausted and then checked
against the source's own testimony. Neither an arbitrary prefix of holders
nor the number of wrappers establishes that a matching edge is absent.
Witness lookup batches share a single verified set and replay the original
order. Keep all placements when returning a selected child. Display order
among eligible peers, records, testimony, containers and details is local
to the graph view. It cannot establish a least-cost path or exhaustive
evidence for an answer.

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
