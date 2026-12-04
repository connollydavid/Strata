# SpillSplit brief coverage (phase 2.5 self-audit, plan/0156)

The modeling brief's bug families, each with its hunt config and what the
checker found, honestly.

| Family | Hunt cfg | Invariants it carries | Found |
|---|---|---|---|
| partial-write visibility | `SpillSplit_hunt_partial.cfg` | `InvListedImpliesComplete`, `InvOrphansNeverCommitted` | holds (33 states exhaustively) |
| reservation leak | `SpillSplit_hunt_leak.cfg` | `InvBudget` | **held after two fixes of the spec itself**: the first draft left `writing` TRUE after the commit member, and the crash then double-decremented the reservation to -1 (caught at 01:33); the frame tuple also omitted `reserved`, which alone made the state space unbounded (the model checker ran past 23M distinct states before the frame fix) |
| orphan adoption sweep | `SpillSplit_hunt_orphan.cfg` | `InvOrphansNeverCommitted`, `InvBudget` | holds |
| reader race (take vs writer) | `SpillSplit_hunt_race.cfg` | `TypeOK`, `InvBudget` | holds; take is only enabled on a committed set, and the commit closes the attempt |
| sync-vs-async serial overlap (two lanes, serve-thread put racing the background writer's take) | none | - | **deferred**: the skeleton has one in-flight lane; the two-lane model belongs with trace validation against the real background writer, per the plan's note that trace validation (phase 3/4) follows the implementation |

What the base cfg (`SpillSplit.cfg`) covers: the whole graph exhaustively with
`TypeOK`, `InvListedImpliesComplete`, `InvBudget`, `InvOrphansNeverCommitted`,
no deadlock: 33 distinct states, 82 generated, depth 7.  Every hunt cfg is also
exhaustive at these bounds (2 stages, one lane, adoption bounded at 2).

The reservation guard is not vacuous: `PutReserve` requires `reserved = 0`
(the serve lane serializes puts, the background writer queues behind it), and
`InvBudget` catches any future action that forgets to return a reservation,
because a crashed-and-returned set leaves 0 and a second in-flight set is
refused by the guard rather than allowed to stack.
