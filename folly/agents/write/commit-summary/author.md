# Commit summaries

Give a colleague the introduction they need before opening the diff. Use the
task context and the diff to understand the work. Assume the reader's normal
technical background.

## Choose what to explain

Omit the Summary when the title gives the reader all the explanation they need.
A sentence is enough when it carries the change and its reason. Add context when
the reader would otherwise have to guess why the change is useful or correct.

When the reader needs background, start with the work the change affects.
Explain the relationships they need to understand the problem or why the change
works. For example, name work the change avoids. If the explanation depends on
an existing step, name its effect on later work. If the order matters, say what
could go wrong in the other order. Use the task context or surrounding code to
establish those facts. Then add the framing the diff lacks: context outside the
changed lines that the reviewer needs to see why the change is right. Picture
the reviewer reading the diff with only your Summary, and give them what they
would otherwise have to work out. Weigh a fuller explanation, which they may
skip, against a bare one, which they may misread. Say what the change does about
the problem as an idea the reviewer can hold while reading the diff, not as a
list of edits.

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
whole explanation before choosing what to rewrite. After drafting, show in your
reply a list that quotes, for each Summary sentence, the changed lines it
paraphrases in any wording or mood, or says "none". Cut a sentence that
paraphrases one edit, unless it is the one sentence that says what the change
does about the problem; keep any reason it gives. If it paraphrases several
edits, replace it with what they share, or cut it. Joining paraphrases of
several edits in one sentence does not make them a shared idea. Leave routine
mechanics and usage instructions to the code and its docs.

Accept any true, clear explanation that serves the reader. Ask for missing
reasons or connections the reviewer needs to understand the change.
