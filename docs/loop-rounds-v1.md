# Loops free what each round made

One call or actor receive can hold 65,536 strings and 65,536 objects at a time.
Programs compiled through the nominal front end used to keep all of them until
the call ended, so a loop that made more failed with `source root failed`.
`to_string`, text literals, `new` and the result of a `send` all count.

Now the compiler frees the strings and objects of a round when the round ends, if
it can show that nothing older still uses them:

- A variable from before the loop may hold text from the round. That text stays.
- Sends, prints, sleeps and writes to actor state are fine, because they copy.
- A round that stores text or an object in an older object or array keeps
  everything, as before. So does one with an operation the analysis does not
  know, such as file, network, channel or `Bytes` operations.

This also covers loops that suspend, calls to other functions in a loop, functions
that call themselves from a loop, and errors that are caught in the round.

Not covered: text in a program without actors or other suspending code, if it
prints. The thread that writes the output may still read that text.

`src/nominal_array_lifetime.rs` has the analysis, which also decides when arrays
are freed. `ores_string_region_release` and `ores_record_region_release` free the
round. A handle from a freed round is refused until its place is used again.

Test: `node tests/loop_rounds_v1.mjs --compiler PATH`.
