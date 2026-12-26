/* Portable pure-C worker thread dispatch for CPU-bound batch kernels inside
 * Laplace-postgres. Worker callbacks MUST NOT invoke PostgreSQL APIs
 * (palloc, elog, ReadBuffer, MemoryContext, LWLocks); they operate strictly
 * on caller-owned C heap buffers while the main backend thread drives I/O. */
#ifndef LAPLACE_PG_THREADS_H
#define LAPLACE_PG_THREADS_H

int lp_pg_default_workers(void);
void lp_pg_parallel_run(int nworkers, void (*fn)(int worker, void *ctx), void *ctx);

#endif
