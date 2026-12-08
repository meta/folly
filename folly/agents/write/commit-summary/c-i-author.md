# Gather commit-message context

For critic-iterate, gather relevant task context before drafting. Reread the
active workstream ledger when one exists.

Use the current request, unsuperseded decisions and sources to recover the goal,
reason for the work, and constraints or choices that explain the approach. The
reason can matter even when it is not itself changed by the diff. Check factual
claims using critic-iterate's Evidence rules when an error could change the
message.

Use `{FA}/write/commit-summary/author.md` to select and explain what the message
needs. Context is input, not a list of facts the Summary must contain. No
particular context format is required; supply facts and reasons, not approved
wording.

Check whether the title suffices before preparing a Summary. Before drafting an
opening from scratch or changing what it explains, record a one-sentence answer
to “What problem is this change meant to solve?” Use the request for the change
and the diff. Use the answer as the opening when it makes sense on its own.
Include setup, examples and earlier work only where they supply information
needed to understand or assess this change.

When review proposes a replacement opening, check it against the task and
sources. Carry its supported reason and necessary context through any edits for
clarity, accuracy or fit with the rest of the Summary.

For a Summary, explain why the current change is worth making in terms of the
work and the people who depend on it. When drafting that explanation, start
without an illustrative example. Use the title and opening together to check
that the reason comes through.
