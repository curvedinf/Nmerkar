# Uruk Frontend and Reactive Client

**Status:** Proposed, version 0.2
**Date:** 2026-12-31
**Scope:** UrukML, client-binding transport, reactive state, components, design variants, and weave orchestration

This document lists capabilities and examples. It does not claim that every capability is implemented already.

## Client bindings

Pure Nmerkar labels can be transported into JavaScript and called through the `uruk` object.

```nmerkar
double: n!
  ret n loose 2 mul strict
```

```js
uruk.double(21) // Promise for 42
```

The generated module contains client-safe labels and their pure dependencies. Server-only operations, shared state, weaves, FFI, and servop implementations stay on the server.

The module is served through `URUK_CLIENT_MODULE` or an equivalent deployment setting. It contains binding names, argument and return types, and other public metadata, but no secrets or unreachable server literals.

## UrukML

UrukML is declarative, HTML-like markup. It supports interpolation, shown bindings, attributes, components, and event metadata.

```html
<p>{text}</p>
<button onClick={saveNote}>Save</button>
```

Nmerkar is not embedded in UrukML. Bindings are referenced through the JavaScript object API.

Inline Nmerkar script blocks are not required. External generated modules and declarative binding references are preferred.

## Reactive state

Each reactive slot contains:

- value and presence;
- pending state;
- error state;
- reload state;
- job generation;
- readiness.

A present null value is different from a pending or missing value.

Examples:

```js
uruk.b('issues')
uruk.pending('saveNote')
uruk.error('saveNote')
uruk.ready('issues')
```

## Binding directions

- **Downlink binding:** a server value published to a client binding.
- **Uplink binding:** a client draft explicitly committed to a servop.
- **Servop stub:** a client-space proxy for a servop. The servop itself executes on the server.

Examples:

```js
uruk.b('text') // downlink value binding

uruk.servops.saveNote({ draft: 'New title' }) // servop stub
```

## Scoped subscriptions

Subscriptions can observe one binding and return an unsubscribe function.

```js
const unsubscribe = uruk.onBinding('text', snapshot => {
  console.log(snapshot.value, snapshot.pending, snapshot.error);
});

unsubscribe();
```

A subscription includes the current snapshot and subsequent relevant transitions. Callbacks receive read-only snapshots.

## Derived values

Derived bindings recompute when their dependencies change.

```js
const dispose = uruk.derived(
  'summary',
  ['profit', 'fees'],
  (profit, fees) => profit - fees
);

dispose();
```

Dependencies are ordered binding names. The compute function receives their values in that order. Derived values are read-only, and disposal stops further recomputation.

## Local model state and uplink bindings

Local model state keeps drafts separate from committed values.

```js
const draft = uruk.model('draft', text);

draft.get();
draft.set('Edited locally');
draft.committed();
```

`get()` returns the current local value. `set(value)` changes local draft state without making a network request. `committed()` returns the last server-confirmed value. Server patches do not overwrite an unsubmitted draft.

An uplink binding commits that draft explicitly:

```js
uruk.servops.saveNote({ draft: draft.get() });
```

## Servops and forms

Servops retain Uruk’s existing behavior:

- authenticated requests and CSRF validation;
- argument schema and type validation;
- owner and revision checks;
- pending submission suppression;
- committed-versus-draft snapshots;
- safe public errors.

Example:

```js
uruk.servops.saveNote({ draft: 'New title' });
```

A successful servop resolves after the server commit and applicable browser patch. A failed servop preserves the author’s draft and committed values.

Route IDs, owner IDs, revisions, and other host-supplied values remain server-controlled. Generated stubs do not let browser code supply them.

## Optional optimistic updates

Optimistic updates can provide immediate feedback with explicit rollback.

```js
uruk.optimistic('status', 'saving', () =>
  uruk.servops.saveNote({ status: 'saving' })
);
```

On a revision conflict, authorization failure, or network failure, the previous committed snapshot is restored when no newer local edit exists. A safe public error is emitted. Optimistic updates never bypass authorization or revision checks and never hide a `409` or `428` response.

## Components and design variants

A component manifest can contain:

- component name;
- public props and types;
- exposed servops;
- allowed design variants;
- optional design tokens.

Example variants for a note component:

```text
note/default
note/card
note/compact
```

Every variant keeps the same props, servops, authorization rules, and reactive contract. Variants are selected from an allowlist.

Patch identity can include component instance, variant, binding path, and expression identity, allowing multiple instances and designs to coexist.

Custom elements or other framework-neutral wrappers are optional for design-system reuse.

## Weave orchestration

A weave is a typed data-flow and control graph. Servop nodes execute on the server. Binding ports carry values and metadata. Downlink edges publish values to client bindings. Uplink edges carry explicit client commits to servop nodes. Control edges express dependencies, deferral, retry, cancellation, and fanout.

### Note flow example

```nmerkar
checkNote: text!
  ret text loose length strict

weave
  source:
    ret input
  check: source!
    source 'checkNote consume
    ret source
save noteFlow!
```

It is submitted with:

```nmerkar
text noteFlow "default" on urbackground consume
```

The developer declares tasks and dependencies. The framework handles scheduling, retries, recovery, transport, and the client projection.

### Pipeline graph example

```nmerkar
weave
  source:
    ret input
  inspect: source!
    source 2 'inspectDealWorker consume
    ret source
  evaluate: inspect!
    inspect 3 'evaluateDealWorker consume
    ret evaluate
  approve: evaluate!
    evaluate 4 'approveDealWorker consume
    ret approve
  publish: approve!
    approve 5 'publishDealWorker consume
    ret publish
save dealFlow!
```

The graph can be submitted with:

```nmerkar
id dealFlow "pipeline" on urbackground consume
```

The browser receives a projection containing allowed bindings and servop stubs. Graph execution and control remain on the server.

Value-dependency edges remain acyclic. Uplink commit edges are explicit and revision-checked rather than creating implicit synchronization loops.

## Patching and event streams

DOM reconciliation preserves focus, local UI state, and unsubmitted drafts. Full-page replacement is not the normal update mechanism.

Durable-job events retain generation, cursor, reconnect, and stale-event handling. A contract-version mismatch causes a fresh authorized page load instead of an incompatible patch.

## Security and migration

The capability boundaries are:

- no arbitrary JavaScript or Nmerkar evaluation in UrukML attributes;
- no `javascript:` URLs or dynamic executable-script insertion;
- no client transport of server-only operations;
- no exposure of private model fields or server diagnostics;
- no weakening of CSRF, owner, revision, or contract checks;
- no loss of exact integer, null, pending, or error distinctions.

The specification uses `servop`, `binding`, and `stub` consistently. Existing UrukML, `data-uruk-*` metadata, `window.uruk` methods, servop schemas, and event-stream behavior are covered by migration tests.

## Conformance examples

The capability set includes examples for:

1. Calling `uruk.double(21)` and receiving `42`.
2. Rejecting a server-only label during client build.
3. Delivering a subscription snapshot and stopping it with `unsubscribe()`.
4. Recomputing and disposing a derived binding.
5. Preserving a local draft across a server patch.
6. Rolling back an optimistic update on a revision conflict without overwriting a newer edit.
7. Selecting an allowed design variant and preserving component patch identity.
8. Preserving focus, drafts, and local UI state during reconciliation.
9. Preserving exact integers, null, pending, and error states.
10. Rejecting `javascript:` URLs and dynamic executable-script insertion.
11. Refreshing safely after a contract-version mismatch.
12. Executing a saved weave and receiving its client projection.

## Implementation phases

### Foundation

- public `uruk` client namespace and binding metadata;
- scoped subscriptions;
- derived bindings;
- local model state;
- migration tests for existing Uruk behavior.

### Components and convenience

- component manifests and design variants;
- optional optimistic updates;
- optional custom-element or island wrappers;
- binding inspector and generated API documentation.

### Optional extensions

Additional browser-scripting or template-evaluation features need separate security and integration review. They are not part of the baseline capability set.
