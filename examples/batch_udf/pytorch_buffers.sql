-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Install vexec, plpython3u, NumPy and PyTorch in the server environment.
CREATE FUNCTION predict_buffers(n integer, x bytea, y bytea) RETURNS bytea
LANGUAGE plpython3u STABLE PARALLEL RESTRICTED AS $python$
import numpy as np
import torch

# The numeric parts are views of the PL/Python bytes. Stack once into the
# writable N-by-2 feature matrix expected by the model.
features = np.stack((np.frombuffer(x, np.float32, count=n),
                     np.frombuffer(y, np.float32, count=n)), axis=1)
mode = plpy.execute("SELECT current_setting('vexec.gpu') AS mode")[0]["mode"]
device = "cuda" if mode == "force" or (mode == "auto" and torch.cuda.is_available()) else "cpu"
if device not in SD:
    model = torch.nn.Linear(2, 1, bias=False, device=device)
    with torch.no_grad():
        model.weight.copy_(torch.tensor([[2., -1.]], device=device))
    SD[device] = model.eval()
with torch.inference_mode():
    values = SD[device](torch.from_numpy(features).to(device)).flatten().cpu().numpy()
valid = np.bitwise_and(np.frombuffer(x, np.uint8, offset=4*n),
                       np.frombuffer(y, np.uint8, offset=4*n))
return values.tobytes() + valid.tobytes()
$python$;

CREATE FUNCTION predict_buffers(x real, y real) RETURNS real
AS '$libdir/vexec', 'vexec_buffer_function'
LANGUAGE C STABLE PARALLEL RESTRICTED SUPPORT vexec.vector_function;
