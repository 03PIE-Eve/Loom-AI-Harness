# Workspace search action lifecycle

The Harness reuses its existing pending action, decision, checkpoint and cancellation path for search. An optional child binds the LLM's search authorization service and Files' search service. Their binding creates a search generation independent of the material reader. The Harness gives Files the approved root and directory after saving its dispatch checkpoint. It stores search receipts under the Run with both action identifiers and digests. Search paths, queries and excerpts stay outside the journal.

The search provider returns a bounded set of matches. Harness checks containment and file digests, then projects the same bounded result for the model body and the LLM's verified navigation. It commits the completion receipt before handing the result back to the LLM's authorization service and resolving the tool call. The existing material recovery port continues to read material receipts. An optional search binding can retire while material actions and reminders remain available.

Contracts 1.17 adds a typed workspace query service for Glob and Regex. Its optional runtime binds the typed LLM authorization and Files query ports. The binding owns its own generation so a provider can retire independently. Both bindings share the same Run reservation, pending actions, approval, dispatch checkpoint and completion ordering. Maintaining a separate lifecycle for pattern tools would permit a Run to consume more than one workspace query and require a second recovery path.

The approved pattern action carries the Files query kind and arguments. Harness checks the scope digest before dispatch, validates the native result shape and paths, then projects at most 20 hits within 4 KiB of compact JSON. It passes the projection to the LLM's authorization service and uses the shared serialization for the model body. The journal adds a digest over the tool name, pattern and include filter to correlate the typed action without retaining query text. The existing literal receipt format and material lookup stay readable.

## Local results beyond the model projection

The Files service already returns a bounded native result. Harness validates each hit before projecting it. When that projection omits verified matches, the original native result can be retained in private journal storage as a versioned artifact. The model body, its receipt digest, and authorization callbacks keep their existing shape. Files' scan limit and Harness' projection limit are reported independently.

Harness saves the artifact only after the completed receipt and the authorization owner's acceptance. The storage key combines the approval ticket with the Run, action, scope, and projection digest. The persisted envelope contains that opaque key and the identity fields. The new Contracts 1.20 read port verifies the envelope, body size and digest. A write failure leaves the approved projection available. The artifact uses the journal's storage lifetime and accepts no caller-supplied path.

## 大型文件读取结果

现有文件读取已取得经过验证的完整 UTF-8 快照，并按已批准的起始行向模型交付最多 4 KiB 的节录。完整快照超过 4 KiB 时，Harness 可将其作为本地只读产物保存在原动作日志所属目录。沿用搜索产物的原子写入和有界校验，读取产物使用独立目录和类型。产物记录包含不透明标识、工作区、Run、动作、选择摘要、节录摘要和原文摘要。工作区文件仅在原动作内读取一次。

Contracts 1.25 增加独立的可选授权和查看服务。Harness 先写原有执行检查点，再凭已批准的单次票据核对来源和留存许可。接入方单独呈现并记录原文留存选择。授权服务缺席或明确只批准节录时沿用现有流程。授权错误停止读取。文件大小上限沿用 Files 的 4 MiB，留存以原始字节大于 4 KiB 为条件。

原收据被授权方接受后，Harness 写入原文并将产物标识与完成记录关联，然后通知授权方。保存或发布失败时结束本轮并撤回产物引用。模型节录继续使用相对文件名、起始行和原有 JSON，产物标识与原文留在本地。重开需要当前授权方按历史范围给予新的查看许可，并通过完成记录和原文字节复核。查看过程读取现有产物。
