-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- CPU inference over borrowed real columns. Requires vexec_python and PyTorch.
CREATE FUNCTION scale_view(b vexec.batch_view) RETURNS void
LANGUAGE plpython3u IMMUTABLE TRANSFORM FOR TYPE vexec.batch_view AS $python$
import torch

a, = b['inputs']
out = b['output']
rows = b['rows']
first, count = b['first'], b['count']
valid = out['validity']
if rows is None and a['slots'] is None:
    # torch.frombuffer shares storage. Use the input tensor only for reading.
    # STRICT on the SQL declaration guarantees validity for selected rows.
    with torch.inference_mode():
        x = torch.frombuffer(a['values'], dtype=torch.float32)[::a['stride']]
        y = torch.frombuffer(out['values'], dtype=torch.float32)[::out['stride']]
        torch.mul(x[first:first+count], 2., out=y[first:first+count])
    for word in range(first//64, (first+count+63)//64):
        lo, hi = max(0, first-word*64), min(64, first+count-word*64)
        valid[word] |= ((1 << (hi-lo))-1) << lo
else:
    # A filter, join, constant or dictionary can require indirection.
    if rows is None:
        rows = range(first, first+count)
    for i, row in enumerate(rows):
        j = row if a['slots'] is None else a['slots'][i]
        out['values'][row*out['stride']] = 2. * a['values'][j*a['stride']]
        valid[row//64] |= 1 << (row%64)
$python$;

CREATE FUNCTION scale_view(real) RETURNS real
AS '$libdir/vexec_python','vexec_python_scalar'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
