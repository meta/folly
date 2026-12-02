# Commit summaries

Give a colleague the introduction they need before opening the diff. Use the
task context for the reason and the diff for the approach. Assume the reader's
normal technical background.

## Choose what to explain

Omit the Summary when the title gives the reader all the explanation they need.
A sentence is enough when it carries the change and its reason. Add context when
the reader would otherwise have to guess why the change is useful or correct.

When the reader needs background, start with the work the change affects.
Explain the relationships they need to understand the problem or why the change
works. For example, name work the change avoids. If the explanation depends on
an existing step, name its effect on later work. If the order matters, say what
could go wrong in the other order. Use the task context or surrounding code to
establish those facts. In the Summary, show how the edit changes the work you
described.

When the Summary gives background before describing the change, mark the start
of the change. Use a heading such as "After" or an opening cue such as "Now ..."
or "To [purpose], ...".

For a refactor, say what did the work before, what takes it over, and why the
move helps. Make preserved behavior clear. If you mention a future change,
distinguish it from the refactor. A simple rename or move may already show what
changed.

## Revise and review

Read the draft as a colleague who has yet to open the diff. Point to the words
that explain the reason and the result. If a reader loses the thread, check the
whole explanation before choosing what to rewrite. Compare each description of a
change with reading the corresponding diff. Keep it when it helps the reviewer
understand the change or an important choice. Leave routine mechanics and usage
instructions to the code and its docs.

Accept any true, clear explanation that serves the reader. Ask for missing
reasons or connections the reviewer needs to understand the change.
