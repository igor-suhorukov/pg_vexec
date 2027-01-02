-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Same model as sklearn.sql, using numeric bytea columns instead of SQL arrays.
CREATE FUNCTION sklearn_predict_buffers(n integer, x bytea, y bytea) RETURNS bytea
LANGUAGE plpython3u STABLE PARALLEL RESTRICTED AS $python$
import joblib
import numpy as np

path = plpy.execute("SELECT coalesce(nullif(current_setting('pgvexec.model_path', true), ''), "
                    "'/tmp/vexec-sklearn-v1.joblib') AS path")[0]["path"]
if SD.get("model_path") != path:
    SD["model"] = joblib.load(path)
    SD["model_path"] = path

# Double-precision values occupy 8*n bytes, followed by validity bits.
xs = np.frombuffer(x, dtype=np.float64, count=n)
ys = np.frombuffer(y, dtype=np.float64, count=n)
validity = np.bitwise_and(np.frombuffer(x, dtype=np.uint8, offset=8*n),
                          np.frombuffer(y, dtype=np.uint8, offset=8*n))
present = np.unpackbits(validity, bitorder="little", count=n).astype(bool)
scores = np.zeros(n, dtype=np.float64)
if present.any():
    # The model receives an owned, writable matrix, with one row per prediction.
    features = np.column_stack((xs[present], ys[present]))
    scores[present] = SD["model"].predict(features)
return scores.tobytes() + validity.tobytes()
$python$;

CREATE FUNCTION sklearn_predict_buffers(x double precision, y double precision)
RETURNS double precision
AS '$libdir/vexec', 'vexec_buffer_function'
LANGUAGE C STABLE PARALLEL RESTRICTED SUPPORT vexec.vector_function;
