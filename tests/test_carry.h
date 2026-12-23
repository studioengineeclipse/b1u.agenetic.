/* tests/test_carry.c, for tests/test_main.c */
#ifndef TEST_CARRY_H
#define TEST_CARRY_H
#include "b1u/flow.h"
int carry_dent(const b1u_flow_net *m, float dent, float *left, float *line, float *spark);
int carry_notch(const b1u_flow_net *m, float deep, double *sharp, double *wide);
#endif
