# SPDX-License-Identifier: Apache-2.0
"""Check dataset identities and version in the server's OpenLineage output."""
from datetime import datetime
import json
from pathlib import Path
import sys
from uuid import UUID

marker = "vexec_parquet lineage "
log = Path(sys.argv[1]).read_text(errors="replace")
events = [json.loads(line.split(marker, 1)[1]) for line in log.splitlines() if marker in line]
event, = events
assert event["eventType"] == "COMPLETE"
assert datetime.fromisoformat(event["eventTime"]).tzinfo
UUID(event["run"]["runId"])
assert int(event["job"]["name"].split(".")[1]) != 0
source, = event["inputs"]
target, = event["outputs"]
assert source["name"] == "org.sales.policy"
assert source["facets"]["version"]["datasetVersion"] == "200"
assert target["name"] == 'public."report""daily"'
assert target["namespace"] == event["job"]["namespace"]
assert "test-token" not in str(event)
