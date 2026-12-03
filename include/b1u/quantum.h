/*
 * B1U quantum circuits on the Atom Fabric.
 *
 * Exact state-vector simulation: each atom holds one complex amplitude of the 2^n state
 * (re/im in memory-stack planes). Every gate is compiled to an atom program that gathers
 * its partner amplitude and applies the 2x2 unitary, so the whole register evolves in
 * parallel across the fabric. Measurement samples with the seeded RNG.
 *
 * This is mathematical quantum simulation: results are exact up to float32 rounding, and
 * cost grows as 2^n (n <= B1U_Q_MAX_QUBITS). It computes what an ideal quantum computer
 * would compute; it does not provide physical quantum speed-up.
 */
#ifndef B1U_QUANTUM_H
#define B1U_QUANTUM_H

#include "b1u/core.h"
#ifdef __cplusplus
extern "C" {
#endif

#define B1U_Q_MAX_QUBITS 22

typedef struct b1u_qsim b1u_qsim;

b1u_qsim *b1u_qsim_new(int nqubits, uint64_t seed, int threads);
void b1u_qsim_free(b1u_qsim *q);
int  b1u_qsim_gate(b1u_qsim *q, const char *name, const int *qubits, int nq, const float *params, int np, char *err, size_t errn);
int  b1u_qsim_probabilities(b1u_qsim *q, double *probs);  /* 2^n entries */
int  b1u_qsim_measure_all(b1u_qsim *q, int shots, uint32_t *counts); /* 2^n counters */
int  b1u_qsim_measure_qubit(b1u_qsim *q, int qubit, int *result);  /* collapses */
double b1u_qsim_norm(b1u_qsim *q);
int  b1u_qsim_nqubits(const b1u_qsim *q);
long b1u_qsim_gate_count(const b1u_qsim *q);

/* run a .b1q circuit program; writes a human-readable + JSON report */
int b1u_quantum_run(const char *src, uint64_t seed, int threads, b1u_buf *report, int json, char *err, size_t errn);

#ifdef __cplusplus
}
#endif

#endif
