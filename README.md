# Loom AI Harness

Harness authorizes and dispatches tools for a Run and records the outcome of each action. [Session](https://github.com/03PIE-Eve/Loom-AI-Session) owns the conversation, materials and scoped authorization ports. [Agent](https://github.com/03PIE-Eve/Loom-AI-Agent) selects actions. Files and Materials implement the read operations. Direct questions can still run without Harness.

## Platform actions

A revocable child exposes `loom.ai.run-tools` while the [capability bridge](https://github.com/03PIE-Eve/Loom-AI-Capability-Bridge) is available. Each run freezes its own tool descriptions. The action journal records approval state, a durable dispatch boundary, an operation ID when available and the final effect. A completed action may still have its result withheld. A missing final receipt after dispatch requires reconciliation and never triggers an automatic retry. The journal stores digests in place of parameters, paths, grants and result bodies.

## Optional local data removal

Version 0.15.0 supports Loom's explicit full uninstall on Windows. Ordinary
uninstall keeps local data. The factory uses the default application-local
`loom-ai-harness` directory and the supplied instances' absolute `journalDir`
and `reminderDir` settings. It checks the writer locks, receipt identities,
workspace read and search artifacts, and the three scheduler stores before
requesting deletion. The same scheduler decoder validates stored snapshots
during startup and removal.

Removal is limited to identified files on fixed local drives. It leaves
directories, unrelated files, source materials and workspace files in place.
It never walks a directory tree. A link, ambiguous owner, damaged record or
busy store stops preflight. A file-system failure during deletion may require
a retry. Artifacts go first so a retry can still verify their receipts, and
each scheduler version marker goes before its independently verifiable snapshot.

## Execution and recovery

One child runtime publishes the Harness. A sibling child binds the material tool and the optional Session material source together. Replacing either changes the published tool generation and cancels pending actions. The Harness keeps its own service identity. Callers supply material metadata. The Harness holds a one-use ticket until Session grants that exact Run/action access. At dispatch it checks out the snapshot and verifies its name, ID and digest before invoking the reader. Missing ownership approval, stale tickets and caller-supplied bodies fail closed.

The owner thread announces each pending approval, accepts one decision and holds the runtime invocation lease until the tool task settles. Removal or cancellation withdraws pending approvals and signals active reads. The journal records each action before requesting approval and again before dispatch. A surviving record of any state reserves that Run/action pair across restarts. An interrupted intent requires a new action after inspection. Results record a digest and material references. The material body stays in the authorized snapshot.

The optional instance configuration field `journalDir` selects an absolute directory. The default is `loom-ai-harness` under the host's application-local data directory. A writer lock protects the journal. Per-action files use hashed names and atomic replacement.

### Read-only action receipts

The workflow runner needs to distinguish a finished read from an interrupted dispatch after restart. Repeating `execute` only reports a duplicate, and reading the private JSON directly would couple the Agent to the journal layout. The optional receipt service provides read-only lookup under the same publisher. Lookup works with the Harness alone, reads one bounded journal record for the requested Run/action, and returns metadata. A completed read requires both persisted approvals, SHA-256 digests of the original snapshot bytes and UTF-8 result text, and exactly the admitted material reference. The consumer verifies its expected action, generation, material and both digests against its own authorized content. UTF-8 decoding may strip a byte order mark.

An existing receipt reserves the action. Awaiting and dispatching describe the last durable checkpoint and do not authorize continuing it. An absent receipt is distinguishable from an unreadable, unrecognized or malformed record. Early records that predate the owner-checkout and approval fields cannot prove a completed authorized result. They produce an unknown receipt and remain reserved for reconciliation.

### Workspace text search

Harness publishes `loom.ai.harness.workspace-search` when the Files search provider and Session authorization service are both active. The tool searches the workspace directory authorized for the current Run. The Harness records the local action and original model tool call identifiers, writes a dispatch checkpoint after the user's approval and checks that the directory matches the authorization ticket. A Run can record one search action.

The Harness verifies that the provider's matches belong to the approved directory and share the requested literal query. It returns up to 20 matches within 4 KiB of encoded results. The model gets relative file names, line numbers and excerpts. Session gets the same matches with file digests for verified navigation. The action receipt stores the search status and digests for the scope and result. Search cancellation waits for the Files operation to settle.

Harness separates permission to run a literal search from permission to keep extra matches. Harness binds the optional `loom.ai.session.workspace-search-retention` provider when accepting the action. Only after Session accepts the completed receipt can the same live provider authorize the full artifact key, including the ticket-derived ID, Run, action, approved scope and model projection digests. An ordinary search with this permission may keep the bounded local result in `journalDir/workspace-search-artifacts`. Search skills and goal searches do not grant that permission. A missing, retired or declining provider leaves the approved projection available without saving the extended list. Existing artifacts remain readable with their original keys.

Harness publishes `loom.ai.harness.workspace-query` when Files and Session publish the typed query ports. Glob returns relative file paths and UTC modification times. Regex returns excerpts and zero-based UTF-16 columns and lengths. Both use the same approval and output limits as literal search. A Run can record one action across all three tools. The typed receipt adds a digest of the tool name, pattern and include filter.

### Same-Run file read

Harness publishes `loom.ai.harness.workspace-read` when the Session read-authorization service and Files text service are active. The model can request one exact file from its current Run's accepted search results. Harness holds a distinct ticket and requests a separate approval. It commits the dispatch checkpoint before checking out the approved file and gives Files the verified root, exact relative path and any required content digest. Literal and regex hits use the discovered digest. A glob path uses its current contents after approval.

Harness verifies the returned snapshot and returns at most 4 KiB of encoded excerpt, starting at the authorized line. A separate Run journal reservation records the action identifiers and selection, file and result digests. It preserves the original search receipt and keeps paths and excerpts outside the journal. Session accepts the completed receipt before Harness returns the result to the caller. Either provider can retire and cancel the read independently of material tools and reminders.

Harness supports local retention for workspace read results over 4 KiB, up to the existing 4 MiB limit. An optional Session authorization service grants retention for the approved read and checks each subsequent local open. The full UTF-8 snapshot stays in the Harness journal area. The model receives the same bounded excerpt with the relative file and line. Older authorization providers continue to use excerpt-only reads.

## Conversation reminders

Harness publishes `loom.ai.harness.reminders` from an independent child runtime. A client supplies its history scope, conversation ID, caller-generated reminder ID, title, prompt, first UTC timestamp in milliseconds and interval. Scheduled dates and relative delays both use that timestamp. Zero interval means once. Repeated reminders use a fixed interval of at least 60 seconds. The caller's history scope must be 64 lowercase hexadecimal characters. Reminder IDs may use up to 128 ASCII letters, digits, underscores and hyphens. The conversation ID, title and prompt support up to 256, 160 and 4096 UTF-16 units respectively.

An owner-thread timer commits due occurrences to the local reminder snapshot. After a gap, the latest eligible interval becomes pending. A pending occurrence keeps its timestamp until confirmed or cancelled. The client records delivery in its own history under the exact scope, reminder ID and occurrence timestamp before acknowledging it. Replaying the same definition, cancelling a retained reminder and acknowledging the latest confirmed occurrence are idempotent. The reminder text stays in the local scheduling and notification path.

The default store is `journalDir/reminders`. Set an absolute `reminderDir` in the Harness instance configuration to choose another location. A separate writer lock, version marker, checksum and atomic snapshot replacement protect the store. A read or commit error is reported to the client. A damaged store can be restored from backup with the instance stopped.

Each history scope supports 128 active reminders and the store supports 1024 active reminders in total. Terminal records occupy a separate retention pool for replay. The store retains them for up to 30 days, the latest 128 per scope and the latest 1024 overall. Expiration and trimming run on the next operation or scheduling tick. Cancelled reminders keep any notifications already recorded in the client's history.

### Calendar schedules

Harness publishes `loom.ai.harness.reminder-calendar`. Create daily reminders with a local hour and minute, weekly reminders with selected ISO weekdays, or Cron reminders with five numeric fields. Each uses an explicit IANA zone available to the installed Qt time-zone backend. The UI lists that backend's identifiers. For example, `0 9 1 * *` fires at 09:00 on the first day of each month. A skipped local time has no occurrence and an ambiguous local time fires once at the earlier UTC instant. The existing reminder port shares the same store, occurrences, acknowledgement and cancellation. A snapshot with calendar entries uses format 2. To downgrade the Harness itself to 0.3.0, restore a format 1 backup in a separate directory.

## Distribution

Harness 0.18.0 pairs with Agent 0.26.0 on Loom 2.2.0. Keep Harness 0.17.0 with Agent 0.25.0 on Loom 2.1.0. Back up the workspace and action journals before switching workbench versions.

Build against Workbench SDK 2.2.0 (contract 9), PluginRuntime 1.0.0 and LoomAiContracts 3.2.0 exactly. Restart the workbench to activate an update. Its Qt plugin ID is `loom.ai.harness`. Select the matching x64 MSVC toolchain and set `PLUGIN_RUNTIME_WORKBENCH_SDK`, `PLUGIN_RUNTIME_QT5152_ROOT` and `LOOM_AI_CONTRACTS` to the installation prefixes.

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
cmake --build --preset msvc-release --target loom_ai_harness_package
```
