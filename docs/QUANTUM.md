# Quantum circuits on the Atom Fabric (`.b1q`)

```
# comment
qubits 5                  # register size (1..22); |0…0> initially
h 0                       # single-qubit gates: i x y z h s sdg t tdg sx
rx(pi/3) 1                # parameters: numbers, pi, -pi/2, 2*pi/3
u3(0.4 1.1 -0.7) 2        # u3(theta phi lambda)
cx 0 1                    # controls first, target last: cx, cz, cy, ch, cp(θ), crz(θ), ccx, ccz, …
mcz 0 1 2 3 4             # multi-controlled (all but last are controls)
swap 0 4
measure 2                 # mid-circuit measurement (collapses, seeded)
qft 3 / iqft 3            # macros on the lowest n qubits
grover marked=19          # full Grover search on the register
ghz 5 / bell
shots 1000                # sample the final distribution
```

Run it with `b1u quantum file.b1q [--json] [--seed N]`, or `POST /quantum` on the live
server.

## How it runs

- Atom *i* stores amplitude ⟨i|ψ⟩: the real part in one plane and the imaginary part in another.
- A gate on target *t* computes the partner index *i* ⊕ 2ᵗ, `gather`s the partner amplitude, applies the 2×2 unitary (gated by the control bits), and writes to a second plane pair.
- Ping-ponging between plane pairs keeps every pass race-free.
- The reported `norm` makes float32 drift visible. It is typically below 10⁻⁵.

## Validation

`bin/b1u-test` runs random 6-qubit circuits (H, X, Y, Z, S, T, SX, RX, RY, RZ, CX, CP)
against an independent complex128 simulator and requires every probability to agree within
2·10⁻⁵. It also checks:

- Bell statistics;
- QFT·IQFT = I;
- Grover success above 0.95 for 5 qubits (10 qubits: 0.99945, matching sin²((2k+1)·asin(2^{−n/2})) for 25 iterations).

This is exact simulation of ideal quantum circuits. Its cost grows as 2ⁿ, so it reproduces
results rather than providing physical quantum speed-up.
