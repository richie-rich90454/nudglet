# PDF Geometry Normalizer workspace example

Open `examples/pdf-geometry-facts.json` in the native workspace or run its plan through the CLI:

```sh
nudglet pdf geometry-plan --manifest ./examples/pdf-geometry-facts.json
```

The manifest states a 612 × 792 point page at 0° and a 612 × 792 point page at 90°. Those values are example caller facts; neither the desktop workspace nor the planner reads a PDF to confirm them. The plan proposes output boxes, rotation normalization, and per-page affine transforms while leaving `pdf_output_written` and `pdf_change_confirmed` false.

After a separate provider has written and reopened an output PDF, the Writer evidence tab can compare caller-supplied reopened page facts with the plan. Supply the exact output byte count and evidence that the plan was applied, then attest whether vector content and embedded image samples were preserved. The verifier checks these supplied claims and page facts; it does not inspect the written file. Without a PDF writer and parser that produce trustworthy evidence, the result must remain incomplete or preservation-unconfirmed.
