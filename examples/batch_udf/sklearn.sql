-- SPDX-License-Identifier: Apache-2.0
-- Requires plpython3u, NumPy, scikit-learn and joblib in the server environment.
-- First run sklearn_train.py in that environment to create the model artifact.
CREATE FUNCTION sklearn_predict_batch(xs double precision[], ys double precision[])
RETURNS double precision[]
LANGUAGE plpython3u STABLE PARALLEL RESTRICTED AS $python$
import joblib
import numpy as np

if "model" not in SD:
    SD["model"] = joblib.load("/tmp/vexec-sklearn-v1.joblib")

# Keep missing features out of the estimator and preserve their result slots.
rows = [i for i in range(len(xs)) if xs[i] is not None and ys[i] is not None]
result = [None] * len(xs)
if rows:
    features = np.asarray([[xs[i], ys[i]] for i in rows], dtype=np.float64)
    scores = SD["model"].predict(features).tolist()
    for i, score in zip(rows, scores):
        result[i] = score
return result
$python$;

CREATE FUNCTION sklearn_predict(x double precision, y double precision)
RETURNS double precision
LANGUAGE SQL STABLE PARALLEL RESTRICTED
RETURN vexec.batch_value(sklearn_predict_batch(ARRAY[x], ARRAY[y]));
