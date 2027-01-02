// SPDX-License-Identifier: BSD-3-Clause
/*
 * acdb-graph FILE.acdb OUT-DIR KEY=VALUE...: write the subgraphs of one graph of a
 * stock calibration file, their tuning and their connections, for voice.py.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "acdb.h"

static const char *dir;

/* The library leaves its log to the program. */
uint32_t ar_log_lvl;
void ar_log(uint32_t level, const char *tag, const char *file, const char *fn,
	    const uint32_t line, const char *format, ...) {}

static void save(const char *name, uint32_t id, const char *suffix, const void *buf, uint32_t size)
{
	char path[4096];
	FILE *f;

	if (id)
		snprintf(path, sizeof(path), "%s/%s_%08x.%s", dir, name, id, suffix);
	else
		snprintf(path, sizeof(path), "%s/%s.%s", dir, name, suffix);
	f = fopen(path, "wb");
	if (!f || fwrite(buf, 1, size, f) != size || fclose(f)) {
		perror(path);
		exit(1);
	}
}

static void ask(uint32_t cmd, void *in, size_t in_size, void *out, size_t out_size)
{
	int ret = acdb_ioctl(cmd, in, in_size, out, out_size);

	if (ret) {
		fprintf(stderr, "ACDB command %#x failed: %d\n", cmd, ret);
		exit(1);
	}
}

int main(int argc, char **argv)
{
	AcdbDataFiles files = { .num_files = 1 };
	AcdbFile delta = {0};
	AcdbKeyValuePair kv[32];
	AcdbGraphKeyVector graph = { 0, kv };
	AcdbGetGraphRsp g = {0};
	AcdbSubGraphList list;
	AcdbBlob conn = {0};
	uint32_t *p, sg;

	if (argc < 4 || argc - 3 > 32) {
		fprintf(stderr, "usage: acdb-graph FILE.acdb OUT-DIR KEY=VALUE...\n");
		return 1;
	}
	dir = argv[2];
	for (int i = 3; i < argc; i++)
		if (sscanf(argv[i], "%x=%x", &kv[i - 3].key, &kv[i - 3].value) != 2)
			return 1;
	graph.num_keys = argc - 3;
	files.acdbFiles[0].fileNameLen =
		snprintf(files.acdbFiles[0].fileName, sizeof(files.acdbFiles[0].fileName), "%s", argv[1]);
	if (acdb_init(&files, &delta)) {
		fprintf(stderr, "cannot read %s\n", argv[1]);
		return 1;
	}

	/* Each query runs twice: for the size, then for the data. */
	ask(ACDB_CMD_GET_GRAPH, &graph, sizeof(graph), &g, sizeof(g));
	g.subgraphs = malloc(g.size);
	ask(ACDB_CMD_GET_GRAPH, &graph, sizeof(graph), &g, sizeof(g));
	p = (uint32_t *)g.subgraphs;
	for (uint32_t i = 0; i < g.num_subgraphs; i++, p += 2 + p[1]) {
		AcdbSgIdGraphKeyVector in = { 1, &sg, graph };
		AcdbSgIdCalKeyVector cal = { 1, &sg, { 0, NULL }, { 0, NULL } };
		AcdbGetSubgraphDataRsp d = {0};
		AcdbBlob np = {0};
		AcdbSgIdPersistCalData per = {0};

		sg = p[0];
		ask(ACDB_CMD_GET_SUBGRAPH_DATA, &in, sizeof(in), &d, sizeof(d));
		d.driver_prop.sub_graph_prop_data = malloc(d.driver_prop.size);
		d.spf_blob.buf = malloc(d.spf_blob.buf_size);
		ask(ACDB_CMD_GET_SUBGRAPH_DATA, &in, sizeof(in), &d, sizeof(d));
		save("sg", sg, "spf", d.spf_blob.buf, d.spf_blob.buf_size);

		/* Not every subgraph has both kinds of tuning. */
		if (!acdb_ioctl(ACDB_CMD_GET_SUBGRAPH_CALIBRATION_DATA_NONPERSIST, &cal, sizeof(cal),
				&np, sizeof(np)) && np.buf_size) {
			np.buf = malloc(np.buf_size);
			ask(ACDB_CMD_GET_SUBGRAPH_CALIBRATION_DATA_NONPERSIST, &cal, sizeof(cal), &np, sizeof(np));
			save("cal", sg, "np", np.buf, np.buf_size);
		}
		if (!acdb_ioctl(ACDB_CMD_GET_SUBGRAPH_CALIBRATION_DATA_PERSIST, &cal, sizeof(cal),
				&per, sizeof(per)) && per.cal_data_size) {
			per.cal_data = malloc(per.cal_data_size);
			ask(ACDB_CMD_GET_SUBGRAPH_CALIBRATION_DATA_PERSIST, &cal, sizeof(cal), &per, sizeof(per));
			save("cal", sg, "p", per.cal_data, per.cal_data_size);
		}
	}
	list = (AcdbSubGraphList){ g.num_subgraphs, g.subgraphs };
	ask(ACDB_CMD_GET_SUBGRAPH_CONNECTIONS, &list, sizeof(list), &conn, sizeof(conn));
	conn.buf = malloc(conn.buf_size);
	ask(ACDB_CMD_GET_SUBGRAPH_CONNECTIONS, &list, sizeof(list), &conn, sizeof(conn));
	save("conn", 0, "spf", conn.buf, conn.buf_size);
	return 0;
}
