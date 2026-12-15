Put every input that ever crashed a fuzz run here (copy it from build/fuzz-artifacts/). `make fuzz-replay` (part of
`make test`) replays them on every build, with plain gcc and the sanitizers, so a fixed crash can never come back.
