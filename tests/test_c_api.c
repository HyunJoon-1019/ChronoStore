#include "chronostore/chrono_c.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "C ABI check failed at line %d: %s\n",          \
                    __LINE__, #cond);                                       \
            return 1;                                                       \
        }                                                                   \
    } while (0)

int main(void) {
    char dir[512];
#ifdef _WIN32
    const char* tmp = getenv("TEMP");
    if (!tmp) tmp = ".";
    snprintf(dir, sizeof(dir), "%s\\chrono_c_test_%d", tmp, (int)getpid());
#else
    snprintf(dir, sizeof(dir), "/tmp/chrono_c_test_%d", (int)getpid());
#endif

    chrono_engine_t* engine = chrono_open(dir, 100, 0);
    CHECK(engine != NULL);

    chrono_tag_t tags[2] = {
        {"env", "prod"},
        {"host", "c-api-01"}
    };

    for (int i = 0; i < 20; ++i) {
        chrono_status_t st = chrono_write(
            engine, "c.metric", tags, 2, (int64_t)(1000 + i * 100), 10.0 + (double)i);
        CHECK(st == CHRONO_OK);
    }

    CHECK(chrono_flush(engine) == CHRONO_OK);

    chrono_stats_t stats;
    CHECK(chrono_get_stats(engine, &stats) == CHRONO_OK);
    CHECK(stats.total_points_written == 20);
    CHECK(stats.segment_count == 1);

    chrono_tag_t filter[1] = {{"env", "prod"}};
    chrono_query_result_t* res = NULL;
    CHECK(chrono_query(engine, "c.metric", filter, 1, 1000, 2900, CHRONO_AGG_RAW, 0, &res) == CHRONO_OK);
    CHECK(res != NULL);
    CHECK(res->series_count == 1);
    CHECK(strcmp(res->series[0].metric, "c.metric") == 0);
    CHECK(res->series[0].point_count == 20);
    CHECK(res->series[0].points[0].value == 10.0);
    CHECK(res->series[0].points[19].value == 29.0);

    chrono_free_query_result(res);
    chrono_close(engine);

    printf("C11 ABI test passed!\n");
    return 0;
}
