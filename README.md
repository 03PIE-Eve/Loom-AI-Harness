# Loom AI Harness

Authorize and dispatch per-run tools and track the outcome of each action.

## Execution and recovery

One child runtime publishes the Harness. A sibling child binds the material tool and the optional 1.2 material source together. Replacing either changes the published tool generation and cancels pending actions. The Harness keeps its own service identity. Callers supply material metadata. The Harness holds a one-use ticket until the LLM's local owner grants that exact Run/action access. At dispatch it checks out the snapshot and verifies its name, ID and digest before invoking the reader. Missing ownership approval, stale tickets and caller-supplied bodies fail closed.

The owner thread announces each pending approval, accepts one decision and holds the runtime invocation lease until the tool task settles. Removal or cancellation withdraws pending approvals and signals active reads. The journal records each action before requesting approval and again before dispatch. A surviving record of any state reserves that Run/action pair across restarts. An interrupted intent requires a new action after inspection. Results record a digest and material references. The material body stays in the authorized snapshot.

The optional instance configuration field `journalDir` selects an absolute directory. The default is `loom-ai-harness` under the host's application-local data directory. A writer lock protects the journal. Per-action files use hashed names and atomic replacement.

## Distribution

This service builds against the installed PluginRuntime SDK and the separately installed LoomAiContracts 1.x CMake package. Its Qt plugin ID is `loom.ai.harness`. Select the matching x64 MSVC toolchain and set `PLUGIN_RUNTIME_WORKBENCH_SDK`, `PLUGIN_RUNTIME_QT5152_ROOT` and `LOOM_AI_CONTRACTS` to the installation prefixes.

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
cmake --build --preset msvc-release --target loom_ai_harness_package
```
