-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Requires plpython3u with PyTorch in the server's Python environment.
CREATE FUNCTION predict_batch(xs real[], ys real[]) RETURNS real[]
LANGUAGE plpython3u STABLE PARALLEL RESTRICTED AS $$
import torch

mode = plpy.execute("SELECT current_setting('vexec.gpu') AS mode")[0]["mode"]
device = "cuda" if mode == "force" or (mode == "auto" and torch.cuda.is_available()) else "cpu"
if device not in SD:
    # A reproducible two-feature inference model. A deployed model can be
    # loaded here from a versioned artifact accessible to the server.
    model = torch.nn.Linear(2, 1, bias=False, device=device)
    with torch.no_grad():
        model.weight.copy_(torch.tensor([[2., -1.]], device=device))
    SD[device] = model.eval()

rows = [i for i in range(len(xs)) if xs[i] is not None and ys[i] is not None]
result = [None] * len(xs)
if rows:
    with torch.inference_mode():
        features = torch.tensor([[xs[i], ys[i]] for i in rows],
                                dtype=torch.float32, device=device)
        scores = SD[device](features).flatten().cpu().tolist()
    for i, score in zip(rows, scores):
        result[i] = score
return result
$$;

CREATE FUNCTION predict(x real, y real) RETURNS real
LANGUAGE SQL STABLE PARALLEL RESTRICTED
RETURN vexec.batch_value(predict_batch(ARRAY[x], ARRAY[y]));

-- Count positive model outputs. Each group sends its selected feature rows
-- to the existing model in one call per batch.
CREATE FUNCTION positive_scores_batch(s bigint, xs real[], ys real[]) RETURNS bigint
LANGUAGE SQL STABLE PARALLEL RESTRICTED
RETURN s + (SELECT count(*) FROM unnest(predict_batch(xs,ys)) AS scores(score) WHERE score>0);

CREATE FUNCTION positive_scores_step(s bigint, x real, y real) RETURNS bigint
LANGUAGE SQL STABLE PARALLEL RESTRICTED
RETURN vexec.batch_state(positive_scores_batch(s,ARRAY[x],ARRAY[y]));

CREATE AGGREGATE positive_predictions(real,real)
(SFUNC=positive_scores_step, STYPE=bigint, INITCOND='0',
 COMBINEFUNC=int8pl, PARALLEL=RESTRICTED);
