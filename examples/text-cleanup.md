# Text Cleanup example

Save this text as `copied-note.txt`:

```text
   “The first
   paragraph.”  

• Next   item  
```

Create a local cleanup preview in the terminal:

```sh
nudglet text cleanup --file ./copied-note.txt
```

The output is:

```text
"The first paragraph."

- Next item
```

The command reads the source file and writes the candidate to standard output; it does not change `copied-note.txt`. To preserve the curly quotes and original prose line break instead, run:

```sh
nudglet text cleanup --file ./copied-note.txt --quotes preserve --no-join-wrapped-lines
```

The desktop workspace offers the same cleanup options with a separate editable preview. Use **Copy preview** to copy that candidate, or **Use preview in input** to replace the in-memory input text after review. Neither action writes to the opened source file.
