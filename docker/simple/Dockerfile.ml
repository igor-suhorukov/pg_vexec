# SPDX-License-Identifier: Apache-2.0
# Build after the matching Parquet image and Dockerfile.cluster.
# docker build -f docker/simple/Dockerfile.ml -t pg_vexec:19-ml .
ARG BASE_IMAGE=pg_vexec:19-parquet
ARG CLUSTER_IMAGE=pg_vexec:19-cluster
FROM ${CLUSTER_IMAGE} AS cluster
FROM ${BASE_IMAGE}
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        "postgresql-plpython3-$PG_MAJOR=$PG_VERSION" \
        python3-numpy python3-scipy python3-sklearn python3-joblib \
 && rm -rf /var/lib/apt/lists/*
COPY --from=cluster /cluster/ /
COPY examples/batch_udf/sklearn_train.py examples/batch_udf/sklearn.sql \
     examples/batch_udf/sklearn_buffers.sql examples/batch_udf/check_sklearn.sql \
     /opt/pgvexec/examples/
# Keep BLAS/OpenMP parallelism bounded; callers can override these variables.
ENV OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1
RUN python3 -c 'import numpy, scipy, sklearn, joblib; print("ML versions:", numpy.__version__, scipy.__version__, sklearn.__version__, joblib.__version__)' \
 && test -f "$(pg_config --sharedir)/extension/plpython3u.control"
