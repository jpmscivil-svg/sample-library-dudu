# Sample Library Dudu

A portable, offline sample library for Windows that never writes to your sounds, built to feed Sampler Dudu.
It is developed through Dudu Genesis. Each change is pre-registered, reviewed by Codex, verified independently, and integrated only after the owner approves the exact commit.

## Where this came from

Until 6 December 2026 this code lived on `library-*` branches of
[jpmscivil-svg/SamplerDudu](https://github.com/jpmscivil-svg/SamplerDudu). It was moved here so that Library work never touches the sampler repository.

- **What was imported:** only `library/`, the pinned sampler `core/` (byte-identical to trial pin `b68acfd`, built read-only) and the Library CI workflow. The history is filtered to those paths.
- **Commit messages:** unchanged, apart from a trailer on every commit:
  `Original-commit: jpmscivil-svg/SamplerDudu@<sha>`.
  Older records cite SamplerDudu hashes. Find any of them with `git log --all --grep <sha>`.
- **Key references:**

  | SamplerDudu | Here | Meaning |
  |---|---|---|
  | `ee629dc` | `90dcff3` | Source of the P-1a trial executable |
  | `10fea90` | `f60980b` | G2a candidate accepted for P-1a readiness |
  | `a57600f` | `34b2d13` | P-1a package scripts (wrapper revision 2) |

- **P-1a provenance** still verifies against SamplerDudu, which is unchanged.
- **Evidence branches:** `evidence/library-n1{1,3,5,7}-before-fix` keep the GPT corrective-round "before" states.
- **CI:** it reads the sampler pins (core tree and the pinned test VST3) from the public sampler repository. It never writes there.

The specifications and review history are kept outside the code, in the project's Drive records (L00 to N30, Fable F00 to F10, Dudu Knowledge Record 6).
