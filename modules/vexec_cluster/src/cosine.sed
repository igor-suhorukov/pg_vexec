# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
# All five distance shaders use the same cosine finish. The upload path
# supplies the two norms. Correct reciprocal rounding before subtracting
# from one, where one ulp can be a large fraction of the distance.
s/float cos_sim = (acc|dot) \/ \(sqrt\(na\) \* sqrt\(nb\)\);/precise float denom = na * nb;\
        precise float ratio = \1 \/ denom;\
        precise float residual = fma(-ratio, denom, \1);\
        precise float cos_sim = ratio + residual \/ denom;/
