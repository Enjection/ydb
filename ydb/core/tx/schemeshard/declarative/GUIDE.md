# Converting an operation

Read `changes.h`, `part.h`, `steps.h`, `declared.h`, `plan.h`, `facts.h` first. They are short. Then the examples:

| Example | Shows |
|---|---|
| `ops/view.cpp` | Create and drop without tablets |
| `ops/resource_pool.cpp` | Create, alter, drop with shared content checks |
| `ops/kesus.cpp` | Tablet, request to the tablet, chains without `Done` |
| `ops/sequence.cpp` | Shared tablet, own rule for the parent |
| `ops/lock.cpp` | `EKind::Own`: own path rules and transaction |
| `requests/move_table.cpp` | Request with many parts |

## A part

The list of members and hooks is at the top of `declared.h`. The order of a request:

1. `Resolve` finds the parent and the target.
2. `CheckRequest`: flags and other checks that do not need the paths.
3. `ParentRule`, `TargetRule`, `CheckTarget`: the common rules or the part's own.
4. `Check`: reads, returns the data for `Apply` or a refusal.
5. `ApplyIf` of the request.
6. `Join` or `ApplyNow`, if the part has them.
7. The common effects of the kind, then `Apply`. Nothing can refuse here.

| Flag of `TPartDesc` | Meaning |
|---|---|
| `Quiet` | Propose publishes nothing, the plan step does |
| `ParentElsewhere` | Another part of the same request changes and publishes the parent |

## Steps

| Step | Stored state | Use |
|---|---|---|
| `TCreateShards` | CreateParts | Asks Hive for the new tablets |
| `TAsk<S, Q>` | S | One request to each tablet, one reply |
| `TAskTwice<S, Q>` | S | Two requests to one tablet, the second needs the first reply |
| `TProposeToDataShards<N>` | ConfigureParts or given | Schema transaction at DataShards |
| `TProposeToColumnShards<B>` | ConfigureParts or given | The same for ColumnShards |
| `TPlan<P>` | Propose | Coordinator and plan step, common effects, `OnPlan` |
| `TWaitShards`, `TWaitColumnShards` | ProposedWaitParts | Reports of the tablets |
| `TWaitPublication` | WaitShadowPathPublication | Subscribers see the paths |
| `TBarrier<S, Name, Action>` | S | Waits for the other parts of the request |
| `TDropAtBarrier` | DeletePathBarrier | A drop that takes effect after the barrier |
| `TDeleteShards`, `TDeleteShardsAfterPlan` | DeleteParts, ProposedDeleteParts | Hive deletes the tablets |
| `TLocal<S, Action>` | S | One local transaction |
| `TOwn<S, State>` | S | A state class of the operation |
| `TDone`, `TDoneInTargetState`, `TDoneUnlocked` | Done | End |

A chain without `Done` ends after its last step. A state is stored by its number, so a chain keeps the states that the old code stored.

## Rules

- One file for one family of objects (`ops/<family>.cpp`), planners in `requests/<name>.cpp`.
- The file defines the same factory functions and request names as the old files. In `ya.make` it takes their place. The old files stay on disk.
- Keep: checks with their statuses and texts, stored type and state numbers, the order of steps, messages to tablets and their fields, which replies count as success, part lists and their order.
- `Check` reads. `Apply` writes and cannot refuse. If the old code refuses after a change, move the refusal to `Check` and hand the parsed data over.
- A step does not see the request. What it needs is stored by `Apply` (object, `TTxState`).
- Memory is changed only through `TChanges`. No `GrabX`, `DbChanges.PersistX`, `GetDB()`, `PublishToSchemeBoard`, counter or version code in an operation. If a stored object has no row in `facts.h`, add one. If a change has no method, use `OnUndo` and `Rows` together.
- `TStateClass` of the old code stays only as `NStep::TOwn`, and only if no common step fits.
- A peer that answers with an unexpected status gets `EReply::Stop`, never an abort.
- What the core already does is not repeated: path creation and removal, usage of the database, gauges, versions, publication, describe cache, dependence on the parent, user attributes of a dropped path.
- Comments: one line or none.

## Common effects

| Kind | In Propose | At the plan step |
|---|---|---|
| Create | Path, usage, gauge; version of the parent; both published | Create step; version of the parent; both published |
| Alter | Path state; nothing published | Path published |
| Drop | Path state; version of the parent; both published | Path dropped, usage, gauge, attributes, rows of `TObject`; both published |
| Own | Nothing | Nothing |
