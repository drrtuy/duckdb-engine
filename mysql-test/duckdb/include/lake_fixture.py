#!/usr/bin/env python3
"""Create the Iceberg table that duckdb_lake_readonly.test reads.

MariaDB never writes to an Iceberg table, so the rows come from another
Iceberg client, PyIceberg here:

    python3 -m venv venv && venv/bin/pip install 'pyiceberg[pyarrow]'
    venv/bin/python lake_fixture.py http://127.0.0.1:8181

The table is <namespace>.events with four rows; an existing one is replaced.
The catalog's warehouse directory must be writable by this script and
readable by mariadbd.
"""

import argparse
import datetime

import pyarrow as pa
from pyiceberg.catalog import load_catalog
from pyiceberg.exceptions import NamespaceAlreadyExistsError, NoSuchTableError

ROWS = [
    (1, "signup", 0.0, datetime.datetime(2026, 12, 1, 10, 0, 0)),
    (2, "purchase", 49.5, datetime.datetime(2026, 12, 2, 11, 30, 0)),
    (3, "purchase", 120.25, datetime.datetime(2026, 12, 3, 9, 15, 0)),
    (4, None, None, None),
]

SCHEMA = pa.schema(
    [
        pa.field("id", pa.int32()),
        pa.field("name", pa.string()),
        pa.field("amount", pa.float64()),
        pa.field("created", pa.timestamp("us")),
    ]
)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("uri", help="REST catalog endpoint")
    parser.add_argument("--warehouse", default="warehouse")
    parser.add_argument("--namespace", default="mtr_lake")
    parser.add_argument("--table", default="events")
    parser.add_argument("--credential", help="OAuth2 client_id:client_secret")
    parser.add_argument("--token", help="bearer token")
    args = parser.parse_args()

    properties = {"type": "rest", "uri": args.uri, "warehouse": args.warehouse}
    if args.credential:
        properties["credential"] = args.credential
    if args.token:
        properties["token"] = args.token
    catalog = load_catalog("fixture", **properties)

    try:
        catalog.create_namespace(args.namespace)
    except NamespaceAlreadyExistsError:
        pass
    name = (args.namespace, args.table)
    try:
        catalog.drop_table(name)
    except NoSuchTableError:
        pass

    table = catalog.create_table(name, schema=SCHEMA)
    columns = list(zip(*ROWS))
    table.append(
        pa.table(
            [pa.array(values, type=field.type) for values, field in zip(columns, SCHEMA)],
            schema=SCHEMA,
        )
    )
    print(
        "%s.%s: %d rows, snapshot %d"
        % (
            args.namespace,
            args.table,
            table.scan().to_arrow().num_rows,
            table.current_snapshot().snapshot_id,
        )
    )


if __name__ == "__main__":
    main()
