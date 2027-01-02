# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Train the scikit-learn example outside PostgreSQL's inference functions."""

import argparse

import joblib
import numpy as np
from sklearn.linear_model import LinearRegression
from sklearn.pipeline import make_pipeline
from sklearn.preprocessing import StandardScaler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", nargs="?", default="/tmp/vexec-sklearn-v1.joblib")
    args = parser.parse_args()

    # Fixed training data gives a known SQL reference: prediction = 2*x - y.
    features = np.asarray([(x, y) for x in range(-2, 3) for y in range(-2, 3)],
                          dtype=np.float64)
    targets = 2 * features[:, 0] - features[:, 1]
    model = make_pipeline(StandardScaler(), LinearRegression())
    model.fit(features, targets)
    joblib.dump(model, args.output)
    print(f"Saved StandardScaler + LinearRegression to {args.output}")


if __name__ == "__main__":
    main()
