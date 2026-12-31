# Nmerkar Uruk

**Native HTTP applications, durable work and live HTML in Nmerkar**  
Language and runtime proposal

Write pages and workers in ordinary `.n` files. Uruk adds native postfix ops to Nmerkar. Bind a value once with `issues! show` and use `issues` directly in HTML or browser scripts. Expose a server label with `updateText action` and bind it directly to a form. The compiler checks both sides of that binding.

## A note editor in `main.n`

The editor loads the current note, checks its spelling and grammar in parallel, and lets the author edit it while the checks run. The two checking services live on workers in the `language` pool. Each returns a validated integer count from 0 through 2,147,483,647.

```nmerkar
"Note" { "owner" "int" "text" "str" } model

weave
  source:
    ret input
  spelling: source!
    ret source "spelling" read
  grammar: source!
    ret source "grammar" read
  total: spelling! grammar!
    ret spelling loose grammar loose add strict
save proofread!

"/notes/:id" editor page
ret serve

editor: id!
  id "Note.text" read text! show
  text proofread "language" on job issues! show
  updateText action

  "
    <form onSubmit={updateText}>
      <label>
        Note
        <textarea name='draft'>{text}</textarea>
      </label>

      <button>Save</button>
      <output pending='Checking…' error='Check failed'>
        Issues found · {format_int(issues)}
      </output>
    </form>
  "
  ret html

updateText: id! draft!
  ret id "Note.text" draft write
```

Three statements connect the editor to its data, workers and browser.

- **`id "Note.text" read text! show`** reads one field, binds it to the local `text` and makes that name available in the component. The owner stays private.
- **`text proofread "language" on job issues! show`** gives the saved weave the text, selects a pool and commits the work. The browser can render a pending `issues` binding as soon as the submission commits.
- **`updateText action`** lets the form call the server label directly. Uruk matches the field named `draft` to `draft!` and supplies `id!` from the route.

Suppose the note has two spelling errors and one grammar error. The browser first renders the editable text and “Checking…”. As soon as both counts arrive, the Nmerkar `add` in `total` produces `3`. The output changes to “Issues found · 3”. Saving a correction starts a new check. If the previous check finishes late, the new text keeps its own result.

## Declarative event bindings

Expose a label once with `action` and refer to it directly from the markup. Uruk generates the event listener, authenticated POST and state update. Ordinary forms, buttons and input changes need no handwritten JavaScript.

### Forms bind by name

Uruk matches each browser argument to a control with the same name. In this editor, the only browser argument is `draft`.

| Source | Binding |
|---|---|
| `updateText action` | Allow this component to invoke the server label. |
| `<form onSubmit={updateText}>` | Run the action on a valid submission, including a keyboard submission. |
| `<textarea name='draft'>{text}</textarea>` | Start with the committed `text`. Pass the current textarea value as `draft!`. |
| `updateText: id! draft!` | Bind `id!` from the authorized route and `draft!` from the form. |

For note 17, changing the text to “New title” sends just `{"draft":"New title"}` as the action arguments. The host resolves `id` to `17`, checks ownership and calls the label in parameter order. Form field order has no effect. The browser cannot override `id` or the current user. Ownership is row metadata, not a browser argument: the current owner may explicitly transfer it with `write`; the transfer revokes the former owner's access, and publication and reconnection recheck the new owner.

Uruk respects built-in form validation and prevents page navigation. It collects only declared browser arguments. The compiler flags a missing named control, an ambiguous scalar binding or an unknown action. The host independently validates the submitted keys, types and permissions. An empty string is a value, so clearing the textarea and saving works.

For an edit form whose arguments all start from shown values, Uruk skips a submit when the fields still match their last committed values. Commands without editable fields run on every deliberate invocation. While a save is pending, Uruk suppresses repeat submissions and disables the submit button. The draft stays editable.

### Buttons and other events

Outside a form submission, a bare action reference passes no browser arguments. An explicit call supplies arguments when the event fires. Rendering the markup never invokes the action.

| Markup | Behavior |
|---|---|
| `<button onClick={clearText}>Clear</button>` | Invoke an exposed `clearText` action. The host supplies the route ID. |
| `<button onClick={updateText('')}>Clear</button>` | Use the existing editor action with an empty string. |
| `<input onChange={updateText($value)}>` | Send the current input value when it changes. |
| `<input type='checkbox' onChange={setPinned($checked)}>` | Send a Boolean to an exposed `setPinned` action. |

The same binding accepts Byrdie’s shorthand. `@click='clearText()'` and `onClick={clearText}` compile to the same listener. `@submit='updateText'` is the short form of `onSubmit={updateText}`. Declare each event once per element. A button with its own click action inside a form defaults to `type='button'` so it cannot also submit the form.

The compiler resolves actions in the current component and checks the number and types of their arguments. `$value` and `$checked` refer to the control carrying the binding. The browser sends only the action arguments. It keeps the DOM event local.

### State after an action

A successful action refreshes the affected `show` bindings. In the editor that updates `text` and starts a new check for `issues`. The browser applies the patch in place, restores the submit control and retains any newer edits. A failed save preserves the draft and leaves the committed values intact. Uruk re-enables submission, sets `$updateText.error` and announces a safe error message. A successful retry clears the error.

## How names cross the boundary

Nmerkar already makes a store such as `text!` pass its value through. Uruk uses that property twice. The local stays available to later Nmerkar expressions, and `show` consumes the value left by the store. The compiler can see the name at that site. It records `text` once for rendering, JavaScript and future updates.

`show` also accepts a named load. This lets a handler calculate with several private locals before choosing its public results.

```nmerkar
detail: id!
  id "Note.text" read body!
  body length size! show
  body loose "\n" split length strict lines! show
  "<p>{format_int(lines)} lines · {format_int(size)} bytes</p>"
  ret html
```

The template can read `lines` and `size`. Nmerkar classifies `split` as coercing, so `loose` applies to the validated string at that operation. `strict` marks the resulting count. The full `body` and `id` stay in the handler. To publish the text too, add `body show`. The compiler rejects an anonymous expression followed by `show`, a duplicate public name or a reference to a private value from the template. A name is local to one component instance.

The same rule gives a JSON endpoint its response schema. Register the route before `ret serve` and put the label anywhere in the file.

```nmerkar
"/api/notes/:id" noteInfo api

noteInfo: id!
  id "Note.text" read content! show
  content length bytes! show
  ret
```

For the text `Clay` this returns `{"content":"Clay","bytes":4}`. The key names come directly from the binds. An API response includes only the values selected by `show`.

## HTML in the source file

The quote marks around the template are Nmerkar’s existing multiline string delimiters. Use single quotes for literal HTML attributes. Braces in the string belong to the template, and braces inside a module script belong to JavaScript. The final `ret html` consumes the string and returns the page response. The same pattern works for a component label.

```nmerkar
isClear: n!
  ret n strict 0 structural_equal bool cast

badge: count!
  count show
  "
    <span class='badge' aria-live='polite'>
      {isClear(count) ? 'All clear' : format_int(count)}
    </span>
  "
  ret html
```

Uruk compiles `isClear` for the native renderer and the browser from the same Nmerkar label. `structural_equal` compares the tags and values. `bool cast` explicitly converts the comparison result to the Boolean the template expects.

The `html` op takes a source literal. Uruk parses it at build time. Editors can highlight the markup, complete `{count}` and navigate from `onSubmit={updateText}` to the `updateText:` server label. Formatting preserves the structure of the surrounding `.n` label. The template parser handles text, attributes, component tags and event expressions. Interpolated values are encoded for their destination. The compiler emits listeners from the bindings. Each listener is scoped to its component instance and removed when that instance unmounts.

### Optional client scripts

The same names are available to scripts for custom interactions.

| Expression in the editor | Meaning |
|---|---|
| `text` | Latest committed text. The textarea holds the local draft. |
| `issues` | A strict integer when ready. The template waits for readiness. Optional JavaScript sees `null` while the result is unavailable. |
| `$issues.pending` | The current check has been accepted and is unfinished. |
| `$issues.ready` | A result has arrived. This also distinguishes a legitimate `null` from a pending value. |
| `$issues.error` | A public error code for a failed check. Worker diagnostics stay on the server. |
| `updateText(draft)` | A promise that resolves once the server has committed the change and the browser has applied the patch. |
| `$updateText.pending` | True during submission. A failed save sets `$updateText.error` and preserves the draft. |

A script reads the latest binding when it runs. A local declaration can shadow a binding, and `const previous = text` takes a snapshot. Component bindings stay out of the global scope. `nk uruk build` emits the reachable helper module as `<output>.client.js`; `nk uruk dev` sets `URUK_CLIENT_MODULE` to it automatically. A production deployment can set `URUK_CLIENT_MODULE` to the same file and include `<script src="/_uruk/client-module.js"></script>` when the page needs the helpers. The module contains only reachable client code; server-only literals are not embedded.

The server evaluates the initial markup. A pending element uses its `pending` text until its dependencies are ready. A failed dependency selects its `error` text. Client scripts run only in the browser. A status patch changes the output in place so it cannot reset a draft or move the cursor.

### Saving while work is in flight

The host tracks the read of `Note.text` by row and revision. `write` runs in a transaction against the revision that the author edited. After commit the host refreshes the affected bindings, advances the generation of `issues` and submits the new check. A revision conflict leaves the draft available for correction.

One event stream carries changes for all mounted components. The initial snapshot includes a replay cursor. Every patch identifies the component instance, binding, generation and revision. The browser ignores duplicates and older generations. After a disconnect it resumes from the cursor or requests a fresh authorized snapshot if the history has expired.

## Strict values on both targets

Uruk uses the existing `strict` and `loose` ops. An ordinary Nmerkar expression keeps its language defaults. **Uruk marks values entering handlers, workers and client bindings strict by default.** In this proposal, a handler can use the same names in its template without repeating their types or writing a client schema.

### What the compiler checks

Nmerkar attaches strictness to a value. The compiler tracks it through stores, copies, containers, calls and returns. A strict operand propagates strictness to the result and the other participating value operands. Function references are exempt. An implicit conversion of a strict value is a build error. The markers disappear before code generation.

An explicit conversion such as `parse_int`, `format_int` or `cast` preserves strictness. `loose` explicitly clears it for the value at that point. Neither annotation validates a type or changes an interface contract.

| Expression | Result under the Nmerkar rules |
|---|---|
| `2 strict 1 add` | Reject. `add` permits implicit conversion even when both operands look numeric. |
| `"41" strict parse_int 1 add` | Reject. The parsed integer is still strict. |
| `"41" strict parse_int loose 1 add strict` | Produce the strict integer `42`. |
| `true strict 1 structural_equal` | Produce `0`. Boolean true and integer one have different tags. |
| `count strict format_int` | Produce a strict string for display. |

In `total`, both worker counts have already passed integer and range checks. `spelling loose grammar loose add strict` clears the markers for that one arithmetic operation and immediately marks the sum strict. The input bounds ensure the sum fits. An invalid worker value fails before `total` runs. A short-lived `loose` value can never relax a model field, action argument or job contract.

### One contract from input to display

The compiler derives the following contract from the model, path, action, registered worker signatures and weave. Both targets consume it. The browser receives only public names, types and allowed actions.

| Value | Type and origin | Enforcement |
|---|---|---|
| `id` | Integer primary key from the route | The host parses the entire path segment and checks the key range. The client cannot set it. |
| `text`, `draft` | Strings from `Note.text` and the matching textarea | Empty text is valid. Reject a number, Boolean, missing field or null. |
| `source` | Frozen string supplied to `proofread` | Validate before enqueue and again against the pinned job version when a worker claims it. |
| `spelling`, `grammar` | Bounded integer results | Check each returned value before recording completion or releasing `total`. |
| `issues` | Integer result of `total` | Check the result, the initial snapshot and each patch. `format_int` renders text without changing the binding. |

**While building**, run Nmerkar’s strictness pass on server labels, worker steps and pure client helpers. Compile checked template expressions, event arguments and both spellings of a binding against the same contracts. The compiler checks names, syntax, arity, form controls, action argument types and label-call argument types against the inferred contracts; the native renderer and browser evaluate the same typed expressions. Use the Nmerkar JavaScript backend to emit a callable module containing only the reachable client helpers. A text slot requires a string, a conditional requires a Boolean, and comparisons preserve type identity. For example, `updateText($checked)` fails at the attribute because the action expects a string. `updateText($value)` on a text input passes.

**At runtime**, generated decoders check the structure, tags, ranges and nullability of every message before use. Ordinary text controls supply strings. Checkboxes supply Booleans. Numeric controls use a schema-directed decoder that consumes the entire value and checks its range. Malformed text, overflow and a numeric string in a typed integer payload all fail. Client checks give immediate feedback. The host repeats validation before any read, write or submission. An invalid patch leaves the last good state intact. Responses, action requests, jobs and patches carry a contract version. Reject an incompatible version before invoking a label and request a fresh page snapshot when the client is stale.

Keep signed 64-bit integers exact. Encode integers outside the JavaScript safe range as a tagged decimal value such as `{"$i64":"9007199254740993"}`. Check the tag, decimal syntax and range before decoding to the Nmerkar integer representation backed by `BigInt` on the client. A bare string remains a string. Missing, null, pending, `false` and zero remain distinct.

**Optional JavaScript** can read public values and call generated proxies. Uruk checks the arguments and results of these calls. Nmerkar’s compile-time guarantees apply to `.n` code and checked template expressions. Arbitrary JavaScript has its own coercion rules. Keep calculations that need Nmerkar strictness in pure `.n` labels such as `isClear`. Only client-reachable pure code may enter the browser bundle. Reject any such label that reaches a private binding or server operation.

### Compiler work required

Both Nmerkar targets already call `check_strictness`. Two gaps matter for Uruk.

1. **Task boundaries.** The current pass stops tracking values across scheduling. A task returning `3 strict` can feed a second task that evaluates `x 1 add` without a diagnostic. Record the type and strictness of each graph edge, including fanout elements, in the build plan before erasing markers. Seed the receiving label from that plan. Reapply the contract at `input`, `read`, job completion, `show`, action entry and browser hydration. A ticket carries a result schema. Its eventual value receives that schema when delivered. The sender cannot set a strictness flag in the payload.
2. **Operation coverage.** At the linked revision the browser compiler accepted `"hello" strict "l" split`, `"hello" strict 0 2 slice` and `5 strict "%d" format` despite their coercion rules. Add the missing two-input `split` effect, correct `slice` to three inputs and model the operands consumed by `format`. Check all Uruk ops for the same problem. If an opaque call prevents checking a protected value, require a typed adapter or reject the build at the call site.

Run the shared analysis before the native and client code paths diverge. Diagnostics should point to the `.n` line, template attribute or worker edge, identify the expected and actual types, and name the operation that would coerce a strict value.

## From one call to a durable weave

A bare Nmerkar label is a function value. A quoted label invokes it. That gives Uruk a compact way to change where a calculation runs and who waits for it. Suppose `checkNote` is an application label taking one string.

| In the page | Execution |
|---|---|
| `text 'checkNote issues! show` | Call the label here and render the count immediately. |
| `[text] checkNote "language" on apply issues! show` | Call it in the language pool and wait for the count. |
| `text checkNote job issues! show` | Queue it in the default pool and send the page once the job is committed. |
| `text checkNote "language" on job issues! show` | Queue it in the language pool. |
| `text proofread "language" on job issues! show` | Queue the saved weave from `main.n` there. |

The template stays the same across all five cases. `on` selects placement. `job` requests durability. `show` determines whether a result reaches the browser. Dropping `show` leaves a private ticket in the local variable. Only the result and its public status can reach the browser.

### What the scheduler knows

In `proofread`, `source` reads the submitted string through `input`. `spelling: source!` and `grammar: source!` can run together. `total: spelling! grammar!` waits for both integers. Each dependency comes from a leading parameter bind, exactly as it does in an ordinary Nmerkar weave.

`save proofread!` constructs the weave once at startup. The job submission freezes its task definitions and input. A graph with one terminal task publishes its result. A graph with several terminals yields a private dictionary keyed by terminal name. Publishing such a graph requires an explicit projection. Normal `run`, `run terminal`, `save` and local execution of a saved weave retain their existing behavior.

For a collection, Nmerkar already has a worker count. This saved weave checks up to four pages at once.

```nmerkar
weave
  pages:
    ret input
  4 reports: pages!
    ret pages "checkPage" read
save batch!
```

`pages!` in `reports` receives one item. Each item carries a stable page ID and the worker returns that ID with its report. Results arrive in completion order, so the view can update the correct row even when the last item finishes first. The `4` is the maximum number of item steps that may run at once; `URUK_FANOUT_MAX_ITEMS` (default 1024) bounds the number of items one submission may expand.

### Worker calls, schedules and writes

A worker owns the resources for the operations registered in its pool. In the editor, `spelling` and `grammar` each accept a string and return an integer. The request knows their contracts. Model weights and service connections stay with the worker. Workers receive the text and return counts. They have no need for the author's identity or session.

A named job also works independently of a page. In a trusted command, `id indexNote job ticket!` submits work. Use `'ticket.status` and `'ticket.events` to inspect it, `'ticket.result` to wait and `'ticket.cancel` to request cancellation. These are receiver methods on the proposed ticket type. A browser action can authorize cancellation without exposing the ticket itself. A ticket is not a capability: every ticket operation checks the same principal as the HTTP job endpoint, so a forged `{__uruk_job:id}` map cannot read another principal's job.

A timer can start a named zero-argument label. Register it before `ret serve`.

```nmerkar
refreshIndex "search" on "15m" every
```

A private follow-up belongs in the action that makes it necessary. Replace `updateText` with this version to index a saved revision. The application label `indexNote` receives the note ID and reads the latest committed revision.

```nmerkar
updateText: id! draft!
  id "Note.text" draft write
  id indexNote "search" on job consume
  ret
```

`consume` discards the local ticket. The host commits the change and its indexing job in the same transaction. A rollback discards both. The indexer uses the revision to avoid overwriting newer content with an older result. Retried submissions of the same action use the original operation key. A timer gets one key per intended firing time.

## Background stage queues

A saved weave can be submitted with `urbackground` and continue after the
request returns. Each task remains a durable ledger step with its own lease,
retry policy, input result, and dependency edges. `urdefer` provides delayed
continuation inside a trusted worker: it exits the current attempt and makes
the step claimable after the requested delay without consuming the retry
budget.

Model writes from background workers require an explicitly trusted pool. Set
`URUK_TRUSTED_POOLS` to a comma-separated list of pool names; those pools get a
request-scoped unit of work in the parent host with the job's recorded user ID
and the normal owner/revision checks. All other pools retain the isolated
read-only worker channel, including in a non-supervised host. `oish-server`
uses `pipeline` for its stage workers and leaves the default pool isolated.

## Operation reference

The Uruk build recognizes the following mnemonics in `.n` source. Nmerkar supplies the surrounding syntax, including function values, parameter binds, pass-through stores, literals, `apply`, `consume`, `weave`, `save`, `run` and `ret`.

| Operation | Operands in source order | Result or effect |
|---|---|---|
| `urmodel` | Name, field schema | Register a persistent model, its primary key, revision and typed field operations. |
| `urpage` | Route pattern, handler | Register a GET handler returning HTML. |
| `urpublic` | Handler | Allow anonymous reads under the guest policy. Actions retain their own authorization. |
| `urme` | None | Supply the authenticated principal for a private server calculation. |
| `urapi` | Route pattern, handler | Register a GET handler whose shown values form a JSON object. |
| `urserve` | None | Start the native host and return its exit status at shutdown. |
| `urfield` | Record ID, `"Model.field"` | Read one authorized model field. |
| `urfields` | List of `{id field}` descriptors | Read authorized fields in descriptor order; `[id field]` pairs are also accepted. |
| `urinvoke` | Input, worker name | Invoke a registered read-only worker operation. |
| `urworker` | Name, callable | Register a read-only worker operation before `ret urserve`. |
| `urwrite` | Record ID, field path, value | Validate and stage one field change in the current transaction. |
| `urwrites` | List of `{id field value}` descriptors | Stage and coalesce changes across rows and models; `[id field value]` triples are also accepted. |
| `urlink` | Source ID, `"Model.ref"`, target ID | Stage a validated many-to-one reference. |
| `urshow` | Named value | Publish the binding in this component. For a ticket, publish its projected result and status. |
| `uraction` | Named label | Expose the label to declarative event bindings and optional scripts as an authenticated POST action. |
| `urhtml` | Literal markup | Render the shown values and generate event listeners for bound actions. |
| `uron` | Callable or saved weave, pool name | Produce a target bound to the named environment. Execution starts at invocation or submission. |
| `urjob` | Arguments, target | Submit a durable run and yield its ticket. In an action the ticket is provisional until commit. |
| `urbackground` | Arguments, target | Submit durable work without waiting for its result; uses the same ticket and idempotency rules as `urjob`. |
| `urdefer` | Delay milliseconds, reason | Defer the current trusted worker step without consuming its retry budget; staged writes or submissions are refused. |
| `urinput` | None | Read the frozen argument supplied to a submitted weave. |
| `urevery` | Zero-argument target, interval | Register recurring work under a service identity. |
| `urstatus` | Ticket | The job’s queued/running/done/failed/cancelled state. |
| `urresult` | Ticket | Wait for and validate the job’s result. |
| `urevents` | Ticket | The job’s durable event history. |
| `urcancel` | Ticket | Request cancellation of the job. |

The original operation names remain deprecated compatibility aliases. New
applications should use the `ur...` forms above. Batch descriptors are ordinary
request-local dictionaries or lists, not native model pointers or capabilities.
A schema field declared `ref:OtherModel` is an integer many-to-one reference;
`urlink` validates its target and does not implicitly traverse linked rows.

Routes require authentication by default. `"/" home public page` permits a guest to load the home page. `me "id" get` retrieves the current user ID inside an authenticated handler. Route parameters bind in path order. The editor’s `id` is an integer inferred from the key of `Note`. An action receives the verified route parameters first and browser arguments afterward. The writable field determines the type of `draft`. An ambiguous contract requires an explicit schema at registration. Conflicting routes and incompatible arguments fail the build.

## Server sandbox

**Use the existing `nks` compiler with its `pure` policy for request handlers, actions and worker steps.** Keep the HTTP listener and durable services in a trusted native host. Uruk needs a restricted interface to that host and a supervisor for compiled processes. The existing eight Nmerkar capabilities can stay unchanged.

### What to keep and what to change

| Current Nmerkar behavior | Uruk decision |
|---|---|
| The default data policy allows filesystem access. The pure policy denies all eight gated capabilities. | Select `pure` explicitly. Give application code no files, shell, FFI, raw memory operations, raw syscalls or host arguments. |
| `--allow` can restore a policy grant. A later `--sandbox` file can tighten it. | The deployment owns compiler flags, package grants and policies. Ignore application and request attempts to select privileges. Verify the final effective policy at build time. |
| The native runtime intersects its baked mask with `NK_CAP_CEILING`. | Launch restricted children with `NK_CAP_CEILING` set to the empty string. An unset variable leaves the baked mask unchanged. Use a fixed policy per process. |
| Console I/O, threads, clocks and computation remain available under `pure`. | Close application stdin, bound and isolate logs, and enforce time, memory, thread and output budgets. Use CPU execution for ordinary requests. Assign accelerators to approved worker pools. |
| Collection pauses while a native weave or detached worker is active. | Keep the accept loop, timers, queue and subscriptions in the host. Finish each application invocation and reclaim its process state. |

Inspect the baseline of the installed compiler with `nks --policy pure --device cpu --caps`. The Uruk build uses those policy and device settings for ordinary handlers and verifies that every gated capability is denied. This inspection describes compiler policy. `nk uruk build` bakes the pure mask, an empty runtime ceiling, and the supervisor default into the delivered artifact. The supervisor also verifies the launched artifact and its runtime restrictions. Development and production follow the same path.

### The only path to application services

At build time, separate startup declarations from request and worker code. `page`, `api`, `model`, `every` and `serve` contribute to a deployment manifest. Only the trusted host may install routes, apply approved migrations, schedule work or open the listener. Code generation for `read`, `write` and `job` uses a private, typed channel supplied by the host. Application code never receives a database handle, arbitrary network client or service credential.

The compiler lists required operations per entry point. Deployment policy sets the maximum grants. The host intersects those two sets with the current principal’s permissions and the specific invocation. It binds the channel to the release, tenant, entry point and request or job identity. Each call must match an allowed operation, resource, argument schema and budget. Unknown targets fail closed. A process cannot grant itself a permission by constructing a message.

| Invocation | Allowed in the note editor |
|---|---|
| `editor` | Read the authorized note’s text, submit `proofread` to `language`, publish `text` and `issues`, and expose `updateText`. |
| `updateText` | Write the authorized note’s text at the expected revision. The optional indexing example requires a separate `indexNote` grant. |
| `spelling` or `grammar` | Read the submitted string, call only the corresponding checking service and return one bounded count. |
| `total` | Receive the two validated counts and return their sum. No model or service calls. |
| Browser | Read published fields and invoke exposed actions through the HTTP host. It has no worker channel or authority to submit arbitrary jobs. |

Recheck access at dispatch, worker claim, write, publication and reconnection. A revoked viewer loses access to pending results. A timer runs as its configured service identity. `on` changes placement and cannot increase authority.

### Isolation and throughput

Compile once per release in a separate build environment. Cache artifacts by source, compiler, target, dependency lock, contract version and effective policy. For low startup latency, keep a bounded pool of prestarted, unused processes. As the initial isolation policy, give each process one invocation, then replace it. Pool expensive resources such as database connections or model weights in trusted services. Measure cold and warm latency, peak memory and queue delay before tuning pool sizes.

For untrusted applications, run native children under a separate OS identity with restricted filesystem and network access, a clean environment and only the required descriptors. On Linux, use process isolation and a restricted syscall policy with cgroup limits for CPU, memory and task count. The supervisor enforces wall-clock deadlines, byte limits and cancellation. On timeout, terminate the invocation, revoke its channel, roll back open work and leave committed jobs recoverable. Refuse an untrusted deployment if the required isolation cannot be established.

The browser target cannot enforce native server permissions. Keep server-only labels and credentials out of its bundle. Run mutually untrusted client applications on separate origins.

## Durable execution and recovery

The host owns sessions, pooled connections, the event stream and a SQLite ledger. A small deployment starts them together with a bounded worker pool.

The example policy restricts note reads and writes to the authenticated owner. The host checks the origin, session, schema and CSRF protection on actions.

**Before replying**, the host commits the plan version, authorized scope, input revision, input values and remaining dependencies. A saved weave contains callable references in memory. The durable record stores registered identifiers and data, excluding executable addresses, credentials and connection handles. A reload can reattach to the run for the same authorized input and revision. GET handlers may submit bounded, reusable read jobs. Mutations require an action or a scheduled service grant.

**During execution**, a worker claims one ready step with an expiring lease. Only the current lease holder can commit. Completion stores the output, releases dependents and records the event atomically. If the grammar worker dies after spelling finishes, its replacement retries grammar and reuses the spelling count. Workers release their slots while waiting for prerequisites.

**On failure**, a bounded retry policy covers transient reads. External writes use stable downstream idempotency keys. An irreversible operation with an unknown outcome and no deduplication support stops for reconciliation. Operators can inspect attempts by ticket, recover a lost handle within its retention window or cancel unfinished work. A deployment may set `URUK_OPERATOR_TOKEN`; requests carrying `X-Uruk-Operator: <token>` can inspect and cancel any job, while ordinary browser requests remain owner-scoped. Closing the page ends its subscription while the job continues. The ledger does not prune history by default; set `URUK_JOB_RETENTION_MS` to a positive millisecond window to delete terminal jobs, their steps and events after that age. Retention is a deployment policy, not an implicit deletion window.

## Implementation and acceptance

A typical project keeps startup in `main.n`. Larger applications can move worker labels to `calls.n` and model registrations to labels in `models.n`; pass all translation units to `nk uruk dev`, `nk uruk build`, and `nk uruk test`. Nmerkar’s existing `pub` and translation-unit rules govern those calls. `nk uruk explain FILE... [--route ROUTE]` prints the compiler’s build plan; with `--route` (or the legacy `FILE ROUTE` form) it limits the output to the matching route’s component, actions, reads, writes, shown values and browser bindings.

Extend the existing Nmerkar mnemonic and opcode tables, parser checks, native code generator and specification together. Keep the Uruk operations scoped to Uruk builds so existing applications can retain their identifiers. Record stack effects and test the opcode table against the language specification. The browser receives compiled templates, generated bindings, any optional client scripts and projected data. Server operations stay in the native runtime. The proposed `nk uruk test` runs the following checks against a disposable database and ledger.

| Test | Expected result |
|---|---|
| Pass a strict operand to `add`, `eq`, `split`, `slice` or `format` without explicit handling. | Both targets reject the operation with the same source location. |
| Feed a strict result through a saved weave to a coercing task. | The build reports the producing and consuming labels. The checked `total` expression passes. |
| Pass a checkbox Boolean to `updateText` or send a forged numeric draft. | The template fails to build. A direct invalid POST fails before a write or enqueue. |
| Return `"2"`, a negative count or an out-of-range integer from a worker. | Reject the result before `total` and preserve the previous committed state. |
| Render zero and round-trip `9007199254740993` on both targets. | Zero is ready. The integer keeps every digit through encoding, hydration and display. |
| Compile a handler that reads a file or launches a process. | The restricted build fails. The editor’s approved `read` continues to work through the host. |
| Try a model write from `total` or revoke access during a job. | The host denies the operation or publication even if a message has a valid shape. |
| Exhaust an invocation’s memory or time budget. | The host stays responsive. The failed invocation cannot commit, and the next request starts cleanly. |
| Submit the editor by button or keyboard with no script block. | One authenticated POST carries `draft`. The route supplies `id`. The page stays in place. |
| Submit unchanged text, then clear it and save. | The unchanged save sends nothing. The second save sends the empty string. |
| Trigger a click action inside the editor form. | Only its click action runs. Rendering and rerendering send no requests. |
| Submit twice while a save is pending and keep typing. | One request runs. Its response preserves the newer draft. |
| Send an extra `id` or reference an unexposed label. | The host rejects the forged argument. The compiler rejects the unexposed action. |
| Reject a save, correct the draft and resubmit. | The form retains the draft and shows the failure state. A successful retry clears the error. |
| Hold grammar after spelling returns `2`. | The note remains editable. Releasing grammar with `1` publishes `3`. |
| Save a correction before the previous result arrives. | The new generation accepts `0` and rejects the old `3`. |
| Kill the request after commit, then restart a worker. | The remaining steps finish and reconnecting recovers the count. |
| Roll back an edit, then retry a committed edit. | The rollback creates no work. The retry reuses the original indexing job. |
| Open the same note as another account. | The host refuses the read, the action and the event subscription. |
| Include markup and a closing script tag in the note. | The browser displays the supplied text literally. |

## Design sources

- [Nmerkar](https://github.com/curvedinf/Nmerkar/blob/43bbe9e6bd476b78d4334d5c668c82b7dae5adc7/SPEC.md) defines the [strictness rules](https://github.com/curvedinf/Nmerkar/blob/43bbe9e6bd476b78d4334d5c668c82b7dae5adc7/SPEC.md#L1684-L1747) and [sandbox controls](https://github.com/curvedinf/Nmerkar/blob/43bbe9e6bd476b78d4334d5c668c82b7dae5adc7/SPEC.md#L2164-L2254). The review also covers its [compiler pass](https://github.com/curvedinf/Nmerkar/blob/43bbe9e6bd476b78d4334d5c668c82b7dae5adc7/comp/src/parse.rs#L3101-L3146), [stack effects](https://github.com/curvedinf/Nmerkar/blob/43bbe9e6bd476b78d4334d5c668c82b7dae5adc7/comp/src/parse.rs#L2517-L2610), [baked policies](https://github.com/curvedinf/Nmerkar/blob/43bbe9e6bd476b78d4334d5c668c82b7dae5adc7/comp/sandbox.ufs) and [native collector](https://github.com/curvedinf/Nmerkar/blob/43bbe9e6bd476b78d4334d5c668c82b7dae5adc7/comp/src/prelude.rs#L632-L636).
- [Wove](https://github.com/curvedinf/wove/blob/c71a5368c431a3a027b1e8e3ea4d8e8d75319034/README.md) connects tasks by parameter name. Its [environments](https://github.com/curvedinf/wove/blob/c71a5368c431a3a027b1e8e3ea4d8e8d75319034/docs/how-to/remote-task-environments.md) separate placement from dependency order.
- [Spun](https://github.com/curvedinf/spun/blob/c0da7586eeefc831064ef29f9f00c2db8338019e/README.md) supplies the model for worker-owned resources, durable call handles, schedules and recovery. Uruk persists the remaining graph with the submission.
- [Byrdie](https://github.com/curvedinf/byrdie/blob/b7a5681458b86f9e307ed5cb4faa4aa19e909c7f/static/js/byrdie.js) exposes fields and methods to a component and applies the returned state. Its [note template](https://github.com/curvedinf/byrdie/blob/b7a5681458b86f9e307ed5cb4faa4aa19e909c7f/templates/components/note.html) binds clicks directly to methods. Uruk extends that pattern to form fields matched by parameter name.
- [OWASP input validation guidance](https://cheatsheetseries.owasp.org/cheatsheets/Input_Validation_Cheat_Sheet.html) informs the independent server checks. The Linux [cgroup v2](https://docs.kernel.org/admin-guide/cgroup-v2.html) and [seccomp](https://docs.kernel.org/userspace-api/seccomp_filter.html) documentation describe the proposed deployment controls.
