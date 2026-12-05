# R-KONTAKT — Kontakt is an input format only (owner clarification, recorded by N25 §8, 5 Dec 2026)

Status: **committed design requirement** for the separately gated import work (R2). Nothing here is implemented in
L0c/L0d or in the G2a preflight; the frozen Sampler Dudu trial is not changed.

## The requirement

1. **Zero Kontakt dependency.** Loading, extracting and converting supported Kontakt-format content needs no Kontakt
   installation and no Kontakt at run time: Dudu never launches, hosts or keeps a background instance of Kontakt, and the
   owner never has to buy or run Kontakt as a routine step.
2. **Three owner options**, each chosen explicitly per library or instrument:
   1. **Load directly** into Sampler Dudu as a reconstructed native, playable kit.
   2. **Extract** the accessible audio permanently as WAV into an owner-selected, durable assets/library location; the
      WAVs are then indexed as ordinary samples.
   3. **Batch-convert** a whole compatible library into preconfigured native Dudu instruments with the original
      mappings, plus a **fidelity report** per instrument.
3. **Metadata kept where representable**: velocity layers, round robins, articulations, microphones, tuning, routing
   and the sample relationships. Anything that cannot be represented is **listed in the fidelity report** — no silent
   drops, no silent simplification.
4. **No hidden dependency.** Native outputs are self-contained or reference durable, owner-controlled extracted WAVs —
   never a Kontakt installation, a temporary cache or the original library container at play time.
5. **Source untouched.** The original library is read only (the same source-protection rules and evidence as the
   library's sources: no writes, no physical operations).
6. **Refuse, never bypass.** Unsupported, unknown or protected (encrypted / licence-locked) content is refused
   explicitly, with the reason. No copy-protection circumvention of any kind.
7. **No universal compatibility promise.** Supported NKI / NKX / NKR / NCW variants are listed by evidence; nothing is
   claimed for versions that have not been tested.

## Constraints carried from R1 (research note, not rechecked upstream in this round)

- Reader candidates and licences must be verified (provenance and licence) before any selection: the Rust `ncw` crate
  (MIT/Apache-2.0) is a candidate; `ni-file` has no licence (do not copy, port or link); ConvertWithMoss (LGPL) is an
  oracle for comparison only under the current strategy; `nkitool`'s licence is unverified.
- No public licence-clear reference NCW corpus was found. Self-made reference fixtures produced with tools the owner is
  already authorised to use are **test evidence only**, never a product dependency, and need separate owner consent;
  licence-clear alternatives are sought first.
- Parsing follows the library's rules: untrusted parsing only in the sandboxed workers within their budgets; all
  writes through SafeWriter into owner-selected roots.

## Gate

R2 (import) stays **separately gated**. P-1a consent does not include extraction or conversion of proprietary Kontakt
content, writing into the owner's library, or redistribution.
