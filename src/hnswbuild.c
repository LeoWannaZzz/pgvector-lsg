/*
 * The HNSW build happens in two phases:
 *
 * 1. In-memory phase
 *
 * In this first phase, the graph is held completely in memory. When the graph
 * is fully built, or we run out of memory reserved for the build (determined
 * by maintenance_work_mem), we materialize the graph to disk (see
 * FlushPages()), and switch to the on-disk phase.
 *
 * In a parallel build, a large contiguous chunk of shared memory is allocated
 * to hold the graph. Each worker process has its own HnswBuildState struct in
 * private memory, which contains information that doesn't change throughout
 * the build, and pointers to the shared structs in shared memory. The shared
 * memory area is mapped to a different address in each worker process, and
 * 'HnswBuildState.hnswarea' points to the beginning of the shared area in the
 * worker process's address space. All pointers used in the graph are
 * "relative pointers", stored as an offset from 'hnswarea'.
 *
 * Each element is protected by an LWLock. It must be held when reading or
 * modifying the element's neighbors or 'heaptids'.
 *
 * In a non-parallel build, the graph is held in backend-private memory. All
 * the elements are allocated in a dedicated memory context, 'graphCtx', and
 * the pointers used in the graph are regular pointers.
 *
 * 2. On-disk phase
 *
 * In the on-disk phase, the index is built by inserting each vector to the
 * index one by one, just like on INSERT. The only difference is that we don't
 * WAL-log the individual inserts. If the graph fit completely in memory and
 * was fully built in the in-memory phase, the on-disk phase is skipped.
 *
 * After we have finished building the graph, we perform one more scan through
 * the index and write all the pages to the WAL.
 */
#include "postgres.h"

#include <math.h>

#include "access/parallel.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "access/xloginsert.h"
#include "catalog/index.h"
#include "catalog/pg_type_d.h"
#include "commands/progress.h"
#include "hnsw.h"
#include "miscadmin.h"
#include "optimizer/optimizer.h"
#include "storage/bufmgr.h"
#include "tcop/tcopprot.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"

#if PG_VERSION_NUM >= 140000
#include "utils/backend_progress.h"
#else
#include "pgstat.h"
#endif

#if PG_VERSION_NUM >= 140000
#include "utils/backend_status.h"
#include "utils/wait_event.h"
#endif

#define PARALLEL_KEY_HNSW_SHARED		UINT64CONST(0xA000000000000001)
#define PARALLEL_KEY_HNSW_AREA			UINT64CONST(0xA000000000000002)
#define PARALLEL_KEY_QUERY_TEXT			UINT64CONST(0xA000000000000003)

static void LsgCountCallback(Relation index, ItemPointer tid, Datum *values,
							 bool *isnull, bool tupleIsAlive, void *state);
static void InitAllocator(HnswAllocator * allocator, void *(*alloc) (Size size, void *state), void *state);
static void InsertSamplingNodesToMainGraph(HnswBuildState *buildstate);
static void BuildLsgSamplingGraph(HnswBuildState *buildstate);
static void SetLsgEntryPoint(HnswBuildState *buildstate);
static void *HnswSharedMemoryAlloc(Size size, void *state);

/*
 * Create the metapage
 */
static void
CreateMetaPage(HnswBuildState * buildstate)
{
	Relation	index = buildstate->index;
	ForkNumber	forkNum = buildstate->forkNum;
	Buffer		buf;
	Page		page;
	HnswMetaPage metap;

	buf = HnswNewBuffer(index, forkNum);
	page = BufferGetPage(buf);
	HnswInitPage(buf, page);

	/* Set metapage data */
	metap = HnswPageGetMeta(page);
	metap->magicNumber = HNSW_MAGIC_NUMBER;
	metap->version = HNSW_VERSION;
	metap->dimensions = buildstate->dimensions;
	metap->m = buildstate->m;
	metap->efConstruction = buildstate->efConstruction;
	metap->entryBlkno = InvalidBlockNumber;
	metap->entryOffno = InvalidOffsetNumber;
	metap->entryLevel = -1;
	metap->insertPage = InvalidBlockNumber;
	if (buildstate->support.useLsg)
	{
		metap->features = HNSW_FEATURE_LSG_AVGDIS;
		((PageHeader) page)->pd_lower =
			((char *) metap + sizeof(HnswMetaPageData)) - (char *) page;
	}
	else
		((PageHeader) page)->pd_lower =
			((char *) metap + HNSW_METAPAGE_BASE_SIZE) - (char *) page;

	MarkBufferDirty(buf);
	UnlockReleaseBuffer(buf);
}

/*
 * Add a new page
 */
static void
HnswBuildAppendPage(Relation index, Buffer *buf, Page *page, ForkNumber forkNum)
{
	/* Add a new page */
	Buffer		newbuf = HnswNewBuffer(index, forkNum);

	/* Update previous page */
	HnswPageGetOpaque(*page)->nextblkno = BufferGetBlockNumber(newbuf);

	/* Commit */
	MarkBufferDirty(*buf);
	UnlockReleaseBuffer(*buf);

	/* Can take a while, so ensure we can interrupt */
	/* Needs to be called when no buffer locks are held */
	LockBuffer(newbuf, BUFFER_LOCK_UNLOCK);
	CHECK_FOR_INTERRUPTS();
	LockBuffer(newbuf, BUFFER_LOCK_EXCLUSIVE);

	/* Prepare new page */
	*buf = newbuf;
	*page = BufferGetPage(*buf);
	HnswInitPage(*buf, *page);
}

/*
 * Create graph pages
 */
static void
CreateGraphPages(HnswBuildState * buildstate)
{
	Relation	index = buildstate->index;
	ForkNumber	forkNum = buildstate->forkNum;
	Size		maxSize;
	HnswElementTuple etup;
	HnswNeighborTuple ntup;
	BlockNumber insertPage;
	HnswElement entryPoint;
	Buffer		buf;
	Page		page;
	HnswElementPtr iter = buildstate->graph->head;
	char	   *base = buildstate->hnswarea;

	/* Calculate sizes */
	maxSize = HNSW_MAX_SIZE;

	/* Allocate once */
	etup = palloc0(HNSW_TUPLE_ALLOC_SIZE);
	ntup = palloc0(HNSW_TUPLE_ALLOC_SIZE);

	/* Prepare first page */
	buf = HnswNewBuffer(index, forkNum);
	page = BufferGetPage(buf);
	HnswInitPage(buf, page);

	while (!HnswPtrIsNull(base, iter))
	{
		HnswElement element = HnswPtrAccess(base, iter);
		Size		etupSize;
		Size		ntupSize;
		Size		combinedSize;
		Pointer		valuePtr = HnswPtrAccess(base, element->value);

		/* Update iterator */
		iter = element->next;

		/* Zero memory for each element */
		MemSet(etup, 0, HNSW_TUPLE_ALLOC_SIZE);

		/* Calculate sizes */
		etupSize = HNSW_ELEMENT_TUPLE_SIZE(VARSIZE_ANY(valuePtr), buildstate->support.useLsg);
		ntupSize = HNSW_NEIGHBOR_TUPLE_SIZE(element->level, buildstate->m);
		combinedSize = etupSize + ntupSize + sizeof(ItemIdData);

		/* Initial size check */
		if (etupSize > HNSW_TUPLE_ALLOC_SIZE)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("index tuple too large")));

		HnswSetElementTuple(base, etup, element, buildstate->support.useLsg);

		/* Keep element and neighbors on the same page if possible */
		if (PageGetFreeSpace(page) < etupSize || (combinedSize <= maxSize && PageGetFreeSpace(page) < combinedSize))
			HnswBuildAppendPage(index, &buf, &page, forkNum);

		/* Calculate offsets */
		element->blkno = BufferGetBlockNumber(buf);
		element->offno = OffsetNumberNext(PageGetMaxOffsetNumber(page));
		if (combinedSize <= maxSize)
		{
			element->neighborPage = element->blkno;
			element->neighborOffno = OffsetNumberNext(element->offno);
		}
		else
		{
			element->neighborPage = element->blkno + 1;
			element->neighborOffno = FirstOffsetNumber;
		}

		ItemPointerSet(&etup->neighbortid, element->neighborPage, element->neighborOffno);

		/* Add element */
		if (PageAddItem(page, (Item) etup, etupSize, InvalidOffsetNumber, false, false) != element->offno)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		/* Add new page if needed */
		if (PageGetFreeSpace(page) < ntupSize)
			HnswBuildAppendPage(index, &buf, &page, forkNum);

		/* Add placeholder for neighbors */
		if (PageAddItem(page, (Item) ntup, ntupSize, InvalidOffsetNumber, false, false) != element->neighborOffno)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));
	}

	insertPage = BufferGetBlockNumber(buf);

	/* Commit */
	MarkBufferDirty(buf);
	UnlockReleaseBuffer(buf);

	entryPoint = HnswPtrAccess(base, buildstate->graph->entryPoint);
	HnswUpdateMetaPage(index, HNSW_UPDATE_ENTRY_ALWAYS, entryPoint, insertPage, forkNum, true);

	pfree(etup);
	pfree(ntup);
}

/*
 * Write neighbor tuples
 */
static void
WriteNeighborTuples(HnswBuildState * buildstate)
{
	Relation	index = buildstate->index;
	ForkNumber	forkNum = buildstate->forkNum;
	int			m = buildstate->m;
	HnswElementPtr iter = buildstate->graph->head;
	char	   *base = buildstate->hnswarea;
	HnswNeighborTuple ntup;

	/* Allocate once */
	ntup = palloc0(HNSW_TUPLE_ALLOC_SIZE);

	while (!HnswPtrIsNull(base, iter))
	{
		HnswElement element = HnswPtrAccess(base, iter);
		Buffer		buf;
		Page		page;
		Size		ntupSize = HNSW_NEIGHBOR_TUPLE_SIZE(element->level, m);

		/* Update iterator */
		iter = element->next;

		/* Zero memory for each element */
		MemSet(ntup, 0, HNSW_TUPLE_ALLOC_SIZE);

		/* Can take a while, so ensure we can interrupt */
		/* Needs to be called when no buffer locks are held */
		CHECK_FOR_INTERRUPTS();

		buf = ReadBufferExtended(index, forkNum, element->neighborPage, RBM_NORMAL, NULL);
		LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
		page = BufferGetPage(buf);

		HnswSetNeighborTuple(base, ntup, element, m);

		if (!PageIndexTupleOverwrite(page, element->neighborOffno, (Item) ntup, ntupSize))
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		/* Commit */
		MarkBufferDirty(buf);
		UnlockReleaseBuffer(buf);
	}

	pfree(ntup);
}

/*
 * Flush pages
 */
static void
FlushPages(HnswBuildState * buildstate)
{
#ifdef HNSW_MEMORY
	elog(INFO, "memory: %zu MB", buildstate->graph->memoryUsed / (1024 * 1024));
#endif

	CreateMetaPage(buildstate);
	CreateGraphPages(buildstate);
	WriteNeighborTuples(buildstate);

	buildstate->graph->flushed = true;
	MemoryContextReset(buildstate->graphCtx);
}

/*
 * Add a heap TID to an existing element
 */
static bool
AddDuplicateInMemory(HnswElement element, HnswElement dup)
{
	LWLockAcquire(&dup->lock, LW_EXCLUSIVE);

	if (dup->heaptidsLength == HNSW_HEAPTIDS)
	{
		LWLockRelease(&dup->lock);
		return false;
	}

	HnswAddHeapTid(dup, &element->heaptids[0]);

	LWLockRelease(&dup->lock);

	return true;
}

/*
 * Find duplicate element
 */
static bool
FindDuplicateInMemory(char *base, HnswElement element)
{
	HnswNeighborArray *neighbors = HnswGetNeighbors(base, element, 0);
	Datum		value = HnswGetValue(base, element);

	for (int i = 0; i < neighbors->length; i++)
	{
		HnswCandidate *neighbor = &neighbors->items[i];
		HnswElement neighborElement = HnswPtrAccess(base, neighbor->element);
		Datum		neighborValue = HnswGetValue(base, neighborElement);

		/* Exit early since ordered by distance */
		if (!datumIsEqual(value, neighborValue, false, -1))
			return false;

		/* Check for space */
		if (AddDuplicateInMemory(element, neighborElement))
			return true;
	}

	return false;
}

/*
 * Add to element list
 */
static void
AddElementInMemory(char *base, HnswGraph * graph, HnswElement element)
{
	SpinLockAcquire(&graph->lock);
	element->next = graph->head;
	HnswPtrStore(base, graph->head, element);
	SpinLockRelease(&graph->lock);
}

/*
 * Update neighbors
 */
static void
UpdateNeighborsInMemory(char *base, HnswSupport * support, HnswElement e, int m)
{
	for (int lc = e->level; lc >= 0; lc--)
	{
		int			lm = HnswGetLayerM(m, lc);
		Size		neighborsSize = HNSW_NEIGHBOR_ARRAY_SIZE(lm);
		HnswNeighborArray *neighbors = palloc(neighborsSize);

		/* Copy neighbors to local memory */
		LWLockAcquire(&e->lock, LW_SHARED);
		memcpy(neighbors, HnswGetNeighbors(base, e, lc), neighborsSize);
		LWLockRelease(&e->lock);

		for (int i = 0; i < neighbors->length; i++)
		{
			HnswCandidate *hc = &neighbors->items[i];
			HnswElement neighborElement = HnswPtrAccess(base, hc->element);

			/* Keep scan-build happy on Mac x86-64 */
			Assert(neighborElement);

			LWLockAcquire(&neighborElement->lock, LW_EXCLUSIVE);
			HnswUpdateConnection(base, HnswGetNeighbors(base, neighborElement, lc), e, hc->distance, lm, NULL, NULL, support, lc == 0 && support->useLsg);
			LWLockRelease(&neighborElement->lock);
		}
	}
}

/*
 * Update graph in memory
 */
static void
UpdateGraphInMemory(HnswSupport * support, HnswElement element, int m, int efConstruction, HnswElement entryPoint, HnswBuildState * buildstate)
{
	HnswGraph  *graph = buildstate->graph;
	char	   *base = buildstate->hnswarea;

	/* Look for duplicate */
	if (FindDuplicateInMemory(base, element))
		return;

	/* Add element */
	AddElementInMemory(base, graph, element);

	/* Update neighbors */
	UpdateNeighborsInMemory(base, support, element, m);

	/* Update entry point if needed (already have lock) */
	if (entryPoint == NULL || element->level > entryPoint->level)
		HnswPtrStore(base, graph->entryPoint, element);
}

/*
 * Insert tuple in memory
 */
static void
InsertTupleInMemory(HnswBuildState * buildstate, HnswElement element)
{
	HnswGraph  *graph = buildstate->graph;
	HnswSupport *support = &buildstate->support;
	HnswElement entryPoint;
	LWLock	   *entryLock = &graph->entryLock;
	LWLock	   *entryWaitLock = &graph->entryWaitLock;
	int			efConstruction = buildstate->efConstruction;
	int			m = buildstate->m;
	char	   *base = buildstate->hnswarea;

	/* Wait if another process needs exclusive lock on entry lock */
	LWLockAcquire(entryWaitLock, LW_EXCLUSIVE);
	LWLockRelease(entryWaitLock);

	/* Get entry point */
	LWLockAcquire(entryLock, LW_SHARED);
	entryPoint = HnswPtrAccess(base, graph->entryPoint);

	/* Prevent concurrent inserts when likely updating entry point */
	if (entryPoint == NULL || element->level > entryPoint->level)
	{
		/* Release shared lock */
		LWLockRelease(entryLock);

		/* Tell other processes to wait and get exclusive lock */
		LWLockAcquire(entryWaitLock, LW_EXCLUSIVE);
		LWLockAcquire(entryLock, LW_EXCLUSIVE);
		LWLockRelease(entryWaitLock);

		/* Get latest entry point after lock is acquired */
		entryPoint = HnswPtrAccess(base, graph->entryPoint);
	}

	/* Find neighbors for element */
	HnswFindElementNeighbors(base, element, entryPoint, NULL, support, m, efConstruction, false, support->useLsg);

	/* Update graph in memory */
	UpdateGraphInMemory(support, element, m, efConstruction, entryPoint, buildstate);

	/* Release entry lock */
	LWLockRelease(entryLock);
}

/*
 * Calculate avgdis for a vector from the LSG sampling layer
 */
static double
CalculateLsgAvgdis(Datum x, HnswBuildState *buildstate)
{
	HnswGraph  *graph = buildstate->graph;
	bool		onDisk = graph->flushed;
	Relation	index = onDisk ? buildstate->index : NULL;
	char	   *base = onDisk ? NULL : buildstate->hnswarea;
	HnswElement entryPoint;

	if (onDisk)
		HnswGetMetaPageInfo(index, NULL, &entryPoint, NULL);
	else
		entryPoint = HnswPtrAccess(base, graph->entryPoint);

	return HnswCalculateAvgdis(base, index, &buildstate->support, x,
							   entryPoint, buildstate->m);
}

/*
 * Insert tuple
 */
static bool
InsertTuple(Relation index, Datum *values, bool *isnull, ItemPointer heaptid, HnswBuildState * buildstate)
{
	HnswGraph  *graph = buildstate->graph;
	HnswElement element;
	HnswAllocator *allocator = &buildstate->allocator;
	HnswSupport *support = &buildstate->support;
	Size		valueSize;
	Pointer		valuePtr;
	LWLock	   *flushLock = &graph->flushLock;
	char	   *base = buildstate->hnswarea;
	Datum		value;
	double		avgdis = 0;

	/* Form index value */
	if (!HnswFormIndexValue(&value, values, isnull, buildstate->typeInfo, support))
		return false;

	/* Get datum size */
	valueSize = VARSIZE_ANY(DatumGetPointer(value));

	/* Keep the in-memory graph stable while calculating avgdis. */
	LWLockAcquire(flushLock, LW_SHARED);

	/* Calculate the LSG trailer value while the in-memory graph is stable. */
	if (support->useLsg)
		avgdis = CalculateLsgAvgdis(value, buildstate);

	/* Are we in the on-disk phase? */
	if (graph->flushed)
	{
		LWLockRelease(flushLock);

		return HnswInsertTupleOnDisk(index, support, value, heaptid, true, avgdis);
	}

	/*
	 * In a parallel build, the HnswElement is allocated from the shared
	 * memory area, so we need to coordinate with other processes.
	 */
	LWLockAcquire(&graph->allocatorLock, LW_EXCLUSIVE);

	/*
	 * Check that we have enough memory available for the new element now that
	 * we have the allocator lock, and flush pages if needed.
	 */
	if (graph->memoryUsed >= graph->memoryTotal)
	{
		LWLockRelease(&graph->allocatorLock);

		LWLockRelease(flushLock);
		LWLockAcquire(flushLock, LW_EXCLUSIVE);

		if (!graph->flushed)
		{
			ereport(NOTICE,
					(errmsg("hnsw graph no longer fits into maintenance_work_mem after " INT64_FORMAT " tuples", (int64) graph->indtuples),
					 errdetail("Building will take significantly more time."),
					 errhint("Increase maintenance_work_mem to speed up builds.")));

			FlushPages(buildstate);
		}

		LWLockRelease(flushLock);

		return HnswInsertTupleOnDisk(index, support, value, heaptid, true, avgdis);
	}

	/* Ok, we can proceed to allocate the element */
	if (support->useLsg)
	{
		/* Non-sampling LSG elements stay on the ground layer */
		element = HnswInitElementWithLevel(base, heaptid, buildstate->m, 0, allocator);
	}
	else
	{
		/* Native HNSW uses the standard random level assignment. */
		element = HnswInitElement(base, heaptid, buildstate->m, buildstate->ml, buildstate->maxLevel, allocator);
	}
	if (support->useLsg)
		element->avgdis = avgdis;

	valuePtr = HnswAlloc(allocator, valueSize);

	/*
	 * We have now allocated the space needed for the element, so we don't
	 * need the allocator lock anymore. Release it and initialize the rest of
	 * the element.
	 */
	LWLockRelease(&graph->allocatorLock);

	/* Copy the datum */
	memcpy(valuePtr, DatumGetPointer(value), valueSize);
	HnswPtrStore(base, element->value, valuePtr);

	/* Create a lock for the element */
	LWLockInitialize(&element->lock, hnsw_lock_tranche_id);

	/* Insert tuple */
	InsertTupleInMemory(buildstate, element);

	/* Release flush lock */
	LWLockRelease(flushLock);

	return true;
}

/*
 * Callback for table_index_build_scan
 */
static void
BuildCallback(Relation index, ItemPointer tid, Datum *values,
			  bool *isnull, bool tupleIsAlive, void *state)
{
	HnswBuildState *buildstate = (HnswBuildState *) state;
	HnswGraph  *graph = buildstate->graph;
	MemoryContext oldCtx;

	/* Skip nulls */
	if (isnull[0])
		return;

	if (buildstate->support.useLsg &&
		hash_search(buildstate->samplingTidHash, tid, HASH_FIND, NULL) != NULL)
		return;

	/* Use memory context */
	oldCtx = MemoryContextSwitchTo(buildstate->tmpCtx);

	/* Insert tuple */
	if (InsertTuple(index, values, isnull, tid, buildstate))
	{
		/* Update progress */
		SpinLockAcquire(&graph->lock);
		pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, ++graph->indtuples);
		SpinLockRelease(&graph->lock);
	}

	/* Reset memory context */
	MemoryContextSwitchTo(oldCtx);
	MemoryContextReset(buildstate->tmpCtx);
}

/*
 * Reservoir-sample heap TIDs for the LSG sampling layer
 */
static void
ReservoirSampleCallback(Relation index, ItemPointer tid, Datum *values,
						bool *isnull, bool tupleIsAlive, void *state)
{
	HnswBuildState *buildstate = (HnswBuildState *) state;

	if (isnull[0])
		return;

	if (buildstate->reservoirCount < buildstate->sampleCount)
	{
		buildstate->reservoirTids[buildstate->reservoirCount] = *tid;
	}
	else
	{
		int64		j = (int64) (RandomDouble() * (buildstate->reservoirCount + 1));

		if (j < buildstate->sampleCount)
			buildstate->reservoirTids[j] = *tid;
	}
	buildstate->reservoirCount++;
}

/*
 * Build a hash for excluding sampled tuples from the ground-layer scan
 */
static void
BuildSamplingTidHash(HnswBuildState *buildstate, ItemPointer tids, int numEntries)
{
	HASHCTL		hashCtl;

	Assert(buildstate->samplingTidHash == NULL);
	Assert(tids != NULL && numEntries > 0);

	MemSet(&hashCtl, 0, sizeof(hashCtl));
	hashCtl.keysize = sizeof(ItemPointerData);
	hashCtl.entrysize = sizeof(ItemPointerHashEntry);
	hashCtl.hcxt = buildstate->lsgCtx;

	buildstate->samplingTidHash = hash_create("Sampling TID hash",
											   numEntries,
											   &hashCtl,
											   HASH_ELEM | HASH_CONTEXT | HASH_BLOBS);

	for (int i = 0; i < numEntries; i++)
		hash_search(buildstate->samplingTidHash, &tids[i],
					HASH_ENTER, NULL);
}

/*
 * Free private LSG sampling state
 */
static void
FreeSamplingLayer(HnswBuildState *buildstate)
{
	if (buildstate->reservoirTids != NULL)
	{
		pfree(buildstate->reservoirTids);
		buildstate->reservoirTids = NULL;
	}
	if (buildstate->samplingTidHash != NULL)
	{
		hash_destroy(buildstate->samplingTidHash);
		buildstate->samplingTidHash = NULL;
	}
	buildstate->reservoirCount = 0;
}

/*
 * Insert a sampled tuple as an L1 element
 */
static void
SamplingNodeInsertCallback(Relation index, ItemPointer tid, Datum *values,
						   bool *isnull, bool tupleIsAlive, void *state)
{
	HnswBuildState *buildstate = (HnswBuildState *) state;
	Datum		value;
	HnswGraph  *graph;
	char	   *base;
	HnswAllocator *allocator;
	Size		valueSize;
	Size		requiredSize;
	MemoryContext oldCtx;
	HnswElement element;
	Pointer		valuePtr;

	if (isnull[0])
		return;

	if (hash_search(buildstate->samplingTidHash, tid, HASH_FIND, NULL) == NULL)
		return;

	/* Detoasted vectors and search candidates live for one tuple. */
	oldCtx = MemoryContextSwitchTo(buildstate->tmpCtx);
	if (!HnswFormIndexValue(&value, values, isnull,
							buildstate->typeInfo, &buildstate->support))
	{
		MemoryContextSwitchTo(oldCtx);
		MemoryContextReset(buildstate->tmpCtx);
		return;
	}

	graph = buildstate->graph;
	base = buildstate->hnswarea;
	allocator = &buildstate->allocator;
	valueSize = VARSIZE_ANY(DatumGetPointer(value));

	requiredSize = MAXALIGN(sizeof(HnswElementData));
	requiredSize = add_size(requiredSize,
							MAXALIGN(sizeof(HnswNeighborArrayPtr) * 2));
	requiredSize = add_size(requiredSize,
							MAXALIGN(HNSW_NEIGHBOR_ARRAY_SIZE(
								HnswGetLayerM(buildstate->m, 0))));
	requiredSize = add_size(requiredSize,
							MAXALIGN(HNSW_NEIGHBOR_ARRAY_SIZE(
								HnswGetLayerM(buildstate->m, 1))));
	requiredSize = add_size(requiredSize, MAXALIGN(valueSize));

	LWLockAcquire(&graph->allocatorLock, LW_EXCLUSIVE);
	if (requiredSize > graph->memoryTotal ||
		graph->memoryUsed > graph->memoryTotal - requiredSize)
	{
		LWLockRelease(&graph->allocatorLock);
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("insufficient shared memory for the LSG sampling layer"),
				 errhint("Increase maintenance_work_mem or build the index serially.")));
	}

	element = HnswInitElementWithLevel(base, tid, buildstate->m, 1, allocator);

	valuePtr = HnswAlloc(allocator, valueSize);
	LWLockRelease(&graph->allocatorLock);

	memcpy(valuePtr, DatumGetPointer(value), valueSize);
	HnswPtrStore(base, element->value, valuePtr);
	LWLockInitialize(&element->lock, hnsw_lock_tranche_id);

	InsertTupleInMemory(buildstate, element);
	MemoryContextSwitchTo(oldCtx);
	MemoryContextReset(buildstate->tmpCtx);

	/* Count heap tuples even when duplicate vectors share one element. */
	SpinLockAcquire(&graph->lock);
	graph->indtuples++;
	SpinLockRelease(&graph->lock);
}

/*
 * Build the LSG sampling layer in parallel-build shared memory
 */
static void
InsertSamplingNodesToSharedGraph(HnswBuildState *buildstate, HnswShared *hnswshared, char *hnswarea)
{
	HnswGraph  *privateGraph = buildstate->graph;
	char	   *privateArea = buildstate->hnswarea;
	HnswAllocator privateAllocator = buildstate->allocator;

	buildstate->graph = &hnswshared->graphData;
	buildstate->hnswarea = hnswarea;
	InitAllocator(&buildstate->allocator, &HnswSharedMemoryAlloc, buildstate);

	InsertSamplingNodesToMainGraph(buildstate);
	BuildLsgSamplingGraph(buildstate);
	SetLsgEntryPoint(buildstate);

	buildstate->graph = privateGraph;
	buildstate->hnswarea = privateArea;
	buildstate->allocator = privateAllocator;
}

/*
 * Insert sampled tuples into the active graph
 */
static void
InsertSamplingNodesToMainGraph(HnswBuildState *buildstate)
{
	IndexInfo *indexInfo = buildstate->indexInfo;
	HnswElement element;
	char	   *base = buildstate->hnswarea;

	buildstate->samplingElementCount = 0;

	table_index_build_scan(buildstate->heap, buildstate->index, indexInfo,
						   true, true, SamplingNodeInsertCallback,
						   (void *) buildstate, NULL);

	element = HnswPtrAccess(base, buildstate->graph->head);
	while (element != NULL)
	{
		if (element->level >= 1)
			buildstate->samplingElementCount++;
		element = HnswPtrAccess(base, element->next);
	}

	if (buildstate->samplingElementCount <= buildstate->support.lsgTopK)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("LSG sampling layer has too few distinct elements"),
				 errdetail("The sampling layer contains %d elements, but lsg_top_k is %d.",
						   buildstate->samplingElementCount,
						   buildstate->support.lsgTopK),
				 errhint("Add more distinct non-NULL vectors or reduce lsg_top_k.")));
}

/* Candidate used while building exact sampling-layer neighborhoods */
typedef struct LsgNeighbor
{
	float		distance;
	int			elementIndex;
} LsgNeighbor;

/*
 * Keep the nearest k sampling-layer candidates
 */
static void
InsertLsgNeighbor(LsgNeighbor *top, int *count, int k,
		   float distance, int elementIndex)
{
	if (*count < k)
	{
		int			pos = *count;

		while (pos > 0 && top[pos - 1].distance < distance)
		{
			top[pos] = top[pos - 1];
			pos--;
		}
		top[pos].distance = distance;
		top[pos].elementIndex = elementIndex;
		(*count)++;
	}
	else if (distance < top[0].distance)
	{
		top[0].distance = distance;
		top[0].elementIndex = elementIndex;
		for (int p = 0; p < k - 1; p++)
		{
			if (top[p].distance < top[p + 1].distance)
			{
				LsgNeighbor tmp = top[p];

				top[p] = top[p + 1];
				top[p + 1] = tmp;
			}
			else
				break;
		}
	}
}

/*
 * Build exact L1 neighborhoods and avgdis values for sampled elements
 */
static void
BuildLsgSamplingGraph(HnswBuildState *buildstate)
{
	HnswGraph *graph = buildstate->graph;
	char	   *base = buildstate->hnswarea;
	HnswSupport *support = &buildstate->support;
	int			k = support->lsgTopK;
	int			lm = HnswGetLayerM(buildstate->m, 1);
	int			sampleCount = buildstate->samplingElementCount;
	Size		vectorsSize;
	Size		elementsSize;
	Size		countsSize;
	Size		topsSize;
	Size		workspaceSize;
	Size		workspaceLimit;
	Datum	   *vectors;
	HnswElement *elements;
	LsgNeighbor *tops;
	int		   *topCounts;
	int			idx = 0;
	HnswElement element;

	if (sampleCount == 0)
		return;

	vectorsSize = mul_size(sampleCount, sizeof(Datum));
	elementsSize = mul_size(sampleCount, sizeof(HnswElement));
	countsSize = mul_size(sampleCount, sizeof(int));
	topsSize = mul_size(mul_size(sampleCount, k),
						sizeof(LsgNeighbor));
	workspaceSize = add_size(add_size(vectorsSize, elementsSize),
							 add_size(countsSize, topsSize));
	workspaceLimit = mul_size((Size) maintenance_work_mem, 1024L) / 4;
	if (workspaceSize > workspaceLimit)
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("LSG exact KNN workspace requires %zu bytes", workspaceSize),
				 errdetail("The workspace limit is %zu bytes (one quarter of maintenance_work_mem).", workspaceLimit),
				 errhint("Increase maintenance_work_mem or reduce lsg_top_k.")));

	vectors = (Datum *) palloc(vectorsSize);
	elements = (HnswElement *) palloc(elementsSize);
	tops = (LsgNeighbor *) palloc0(topsSize);
	topCounts = (int *) palloc0(countsSize);

	element = HnswPtrAccess(base, graph->head);
	while (element != NULL)
	{
		if (element->level >= 1)
		{
			if (idx >= sampleCount)
				ereport(ERROR,
						(errcode(ERRCODE_DATA_CORRUPTED),
						 errmsg("LSG sampling graph contains more elements than expected")));
			vectors[idx] = HnswGetValue(base, element);
			elements[idx] = element;
			idx++;
		}
		element = HnswPtrAccess(base, element->next);
	}

	if (idx != sampleCount)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg("LSG sampling graph element count mismatch"),
				 errdetail("Expected %d elements, found %d.", sampleCount, idx)));

	for (int i = 0; i < sampleCount; i++)
	{
		LsgNeighbor *left = tops + i * k;

		CHECK_FOR_INTERRUPTS();

		for (int j = i + 1; j < sampleCount; j++)
		{
			LsgNeighbor *right = tops + j * k;
			float		distance;

			distance = (float) DatumGetFloat8(FunctionCall2Coll(
				support->procinfo, support->collation, vectors[i], vectors[j]));
			InsertLsgNeighbor(left, &topCounts[i], k, distance, j);
			InsertLsgNeighbor(right, &topCounts[j], k, distance, i);
		}
	}

	for (int i = 0; i < sampleCount; i++)
	{
		LsgNeighbor *top = tops + i * k;
		HnswNeighborArray *neighbors = HnswGetNeighbors(base, elements[i], 1);
		int			neighborCount = Min(topCounts[i], lm);
		double		sum = 0.0;

		neighbors->closerSet = false;
		neighbors->length = neighborCount;
		for (int j = 0; j < neighborCount; j++)
		{
			int			sourceIndex = topCounts[i] - 1 - j;
			int			neighborIndex = top[sourceIndex].elementIndex;

			HnswPtrStore(base, neighbors->items[j].element,
						 elements[neighborIndex]);
			neighbors->items[j].distance = top[sourceIndex].distance;
			neighbors->items[j].closer = false;
		}

		for (int j = 0; j < topCounts[i]; j++)
			sum += (double) top[j].distance;
		Assert(topCounts[i] == k);
		elements[i]->avgdis = sum / k;
		if (!isfinite(elements[i]->avgdis))
			ereport(ERROR,
					(errcode(ERRCODE_DATA_EXCEPTION),
					 errmsg("LSG avgdis is not finite")));
	}

	pfree(topCounts);
	pfree(tops);
	pfree(elements);
	pfree(vectors);
}

/*
 * Use the largest L1 avgdis as the LSG entry point
 */
static void
SetLsgEntryPoint(HnswBuildState *buildstate)
{
	HnswGraph  *graph = buildstate->graph;
	char	   *base = buildstate->hnswarea;
	HnswElement best = NULL;
	double		bestAvgdis = -1.0;
	HnswElement element;

	element = HnswPtrAccess(base, graph->head);
	while (element != NULL)
	{
		if (element->level >= 1 && element->avgdis > bestAvgdis)
		{
			best = element;
			bestAvgdis = element->avgdis;
		}
		element = HnswPtrAccess(base, element->next);
	}

	if (best != NULL)
		HnswPtrStore(base, graph->entryPoint, best);
}

/*
 * Select the tuples used to build the LSG sampling layer
 */
static void
BuildSamplingLayer(HnswBuildState *buildstate)
{
	IndexInfo  *indexInfo = buildstate->indexInfo;

	table_index_build_scan(buildstate->heap, buildstate->index, indexInfo,
						   true, true, LsgCountCallback, (void *) buildstate, NULL);

	if (buildstate->totalTuples < LSG_MIN_BUILD_TUPLES)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("LSG index requires at least %d non-NULL vectors",
						LSG_MIN_BUILD_TUPLES),
				 errdetail("The table contains " INT64_FORMAT " non-NULL vectors.",
						   buildstate->totalTuples)));

	/* Clamp before narrowing the heap cardinality to a sample size. */
	buildstate->sampleCount = (int) Min(buildstate->totalTuples * LSG_SAMPLE_RATIO,
										LSG_MAX_SAMPLE_NUM);
	buildstate->sampleCount = Max(buildstate->sampleCount, LSG_MIN_SAMPLE_NUM);

	buildstate->reservoirTids = (ItemPointer) palloc(buildstate->sampleCount * sizeof(ItemPointerData));
	buildstate->reservoirCount = 0;

	table_index_build_scan(buildstate->heap, buildstate->index, indexInfo,
						   true, true, ReservoirSampleCallback, (void *) buildstate, NULL);

	if (buildstate->reservoirCount == 0)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("LSG sampling found no non-NULL vectors")));
	buildstate->sampleCount = Min(buildstate->sampleCount, buildstate->reservoirCount);
	BuildSamplingTidHash(buildstate, buildstate->reservoirTids, buildstate->sampleCount);
	buildstate->samplingElementCount = 0;
}

/*
 * Count non-NULL vectors before reservoir sampling
 */
static void
LsgCountCallback(Relation index, ItemPointer tid, Datum *values,
				 bool *isnull, bool tupleIsAlive, void *state)
{
	HnswBuildState *buildstate = (HnswBuildState *) state;

	if (isnull[0])
		return;

	buildstate->totalTuples++;
}

/*
 * Initialize the graph
 */
static void
InitGraph(HnswGraph * graph, char *base, Size memoryTotal)
{
	/* Initialize the lock tranche if needed */
	HnswInitLockTranche();

	HnswPtrStore(base, graph->head, (HnswElement) NULL);
	HnswPtrStore(base, graph->entryPoint, (HnswElement) NULL);
	graph->memoryUsed = 0;
	graph->memoryTotal = memoryTotal;
	graph->flushed = false;
	graph->indtuples = 0;
	SpinLockInit(&graph->lock);
	LWLockInitialize(&graph->entryLock, hnsw_lock_tranche_id);
	LWLockInitialize(&graph->entryWaitLock, hnsw_lock_tranche_id);
	LWLockInitialize(&graph->allocatorLock, hnsw_lock_tranche_id);
	LWLockInitialize(&graph->flushLock, hnsw_lock_tranche_id);
}

/*
 * Initialize an allocator
 */
static void
InitAllocator(HnswAllocator * allocator, void *(*alloc) (Size size, void *state), void *state)
{
	allocator->alloc = alloc;
	allocator->state = state;
}

/*
 * Memory context allocator
 */
static void *
HnswMemoryContextAlloc(Size size, void *state)
{
	HnswBuildState *buildstate = (HnswBuildState *) state;
	void	   *chunk = MemoryContextAlloc(buildstate->graphCtx, size);

	buildstate->privateGraph->memoryUsed = MemoryContextMemAllocated(buildstate->graphCtx, false);

	return chunk;
}

/*
 * Shared memory allocator
 */
static void *
HnswSharedMemoryAlloc(Size size, void *state)
{
	HnswBuildState *buildstate = (HnswBuildState *) state;
	void	   *chunk = buildstate->hnswarea + buildstate->graph->memoryUsed;

	buildstate->graph->memoryUsed += MAXALIGN(size);
	return chunk;
}

/*
 * Initialize private LSG build state
 */
static void
InitLsg(HnswBuildState * buildstate)
{
	buildstate->sampleCount = 0;
	buildstate->totalTuples = 0;
	buildstate->reservoirTids = NULL;
	buildstate->reservoirCount = 0;
	buildstate->samplingTidHash = NULL;
	buildstate->samplingElementCount = 0;
}

/*
 * Initialize the build state
 */
static void
InitBuildState(HnswBuildState * buildstate, Relation heap, Relation index, IndexInfo *indexInfo, ForkNumber forkNum)
{
	char	   *distanceFunction;

	buildstate->heap = heap;
	buildstate->index = index;
	buildstate->indexInfo = indexInfo;
	buildstate->forkNum = forkNum;

	buildstate->typeInfo = HnswGetTypeInfo(index);
	buildstate->m = HnswGetM(index);
	buildstate->efConstruction = HnswGetEfConstruction(index);
	buildstate->dimensions = TupleDescAttr(index->rd_att, 0)->atttypmod;

	/* Disallow varbit since require fixed dimensions */
	if (TupleDescAttr(index->rd_att, 0)->atttypid == VARBITOID)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("type not supported for hnsw index")));

	/* Require column to have dimensions to be indexed */
	if (buildstate->dimensions < 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("column does not have dimensions")));

	if (buildstate->dimensions > buildstate->typeInfo->maxDimensions)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("column cannot have more than %d dimensions for hnsw index", buildstate->typeInfo->maxDimensions)));

	if (buildstate->efConstruction < 2 * buildstate->m)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("ef_construction must be greater than or equal to 2 * m")));

	buildstate->reltuples = 0;
	buildstate->indtuples = 0;

	/* Get support functions */
	HnswInitSupport(&buildstate->support, index);

	if (buildstate->support.useLsg)
	{
		/* LSG currently relies on the vector L2 distance semantics. */
		distanceFunction = get_func_name(buildstate->support.procinfo->fn_oid);
		if (HnswOptionalProcInfo(index, HNSW_TYPE_INFO_PROC) != NULL ||
			distanceFunction == NULL ||
			strcmp(distanceFunction, "vector_l2_squared_distance") != 0)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("LSG is only supported for vector_l2_ops indexes")));
		pfree(distanceFunction);
		InitLsg(buildstate);
	}

	/* Abort cleanup may release graph locks after the build stack unwinds. */
	buildstate->privateGraph = palloc(sizeof(HnswGraph));
	InitGraph(buildstate->privateGraph, NULL, (Size) maintenance_work_mem * 1024L);
	buildstate->graph = buildstate->privateGraph;
	buildstate->ml = HnswGetMl(buildstate->m);
	buildstate->maxLevel = HnswGetMaxLevel(buildstate->m);

	buildstate->graphCtx = GenerationContextCreate(CurrentMemoryContext,
												   "Hnsw build graph context",
#if PG_VERSION_NUM >= 150000
												   1024 * 1024, 1024 * 1024,
#endif
												   1024 * 1024);
	buildstate->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
											   "Hnsw build temporary context",
											   ALLOCSET_DEFAULT_SIZES);

	if (buildstate->support.useLsg)
		buildstate->lsgCtx = AllocSetContextCreate(CurrentMemoryContext,
												   "LSG context",
												   ALLOCSET_DEFAULT_SIZES);
	else
		buildstate->lsgCtx = NULL;

	InitAllocator(&buildstate->allocator, &HnswMemoryContextAlloc, buildstate);

	buildstate->hnswleader = NULL;
	buildstate->hnswshared = NULL;
	buildstate->hnswarea = NULL;
}

/*
 * Free resources
 */
static void
FreeBuildState(HnswBuildState * buildstate)
{
	if (buildstate->support.useLsg)
		FreeSamplingLayer(buildstate);

	MemoryContextDelete(buildstate->graphCtx);
	pfree(buildstate->privateGraph);
	MemoryContextDelete(buildstate->tmpCtx);
	if (buildstate->lsgCtx != NULL)
		MemoryContextDelete(buildstate->lsgCtx);
}

/*
 * Within leader, wait for end of heap scan
 */
static double
ParallelHeapScan(HnswBuildState * buildstate)
{
	HnswShared *hnswshared = buildstate->hnswleader->hnswshared;
	int			nparticipanttuplesorts;
	double		reltuples;

	nparticipanttuplesorts = buildstate->hnswleader->nparticipanttuplesorts;
	for (;;)
	{
		SpinLockAcquire(&hnswshared->mutex);
		if (hnswshared->nparticipantsdone == nparticipanttuplesorts)
		{
			buildstate->graph = &hnswshared->graphData;
			buildstate->hnswarea = buildstate->hnswleader->hnswarea;
			reltuples = hnswshared->reltuples;
			SpinLockRelease(&hnswshared->mutex);
			break;
		}
		SpinLockRelease(&hnswshared->mutex);

		ConditionVariableSleep(&hnswshared->workersdonecv,
							   WAIT_EVENT_PARALLEL_CREATE_INDEX_SCAN);
	}

	ConditionVariableCancelSleep();

	return reltuples;
}

/*
 * Perform a worker's portion of a parallel insert
 */
static void
HnswParallelScanAndInsert(Relation heapRel, Relation indexRel,
						  HnswShared *hnswshared, char *hnswarea,
						  bool progress, char *samplingTidsArea)
{
	HnswBuildState buildstate;
	TableScanDesc scan;
	double		reltuples;
	IndexInfo  *indexInfo;

	/* Join parallel scan */
	indexInfo = BuildIndexInfo(indexRel);
	indexInfo->ii_Concurrent = hnswshared->isconcurrent;
	InitBuildState(&buildstate, heapRel, indexRel, indexInfo, MAIN_FORKNUM);
	buildstate.graph = &hnswshared->graphData;
	buildstate.hnswarea = hnswarea;
	InitAllocator(&buildstate.allocator, &HnswSharedMemoryAlloc, &buildstate);

	if (buildstate.support.useLsg)
	{
		/*
		 * LaunchParallelWorkers runs after the leader finishes L1. The hash
		 * copies each key, so no private reservoir is needed in a worker.
		 */
		BuildSamplingTidHash(&buildstate, (ItemPointer) samplingTidsArea,
							 hnswshared->samplingTidCount);
	}

	scan = table_beginscan_parallel(heapRel,
									ParallelTableScanFromHnswShared(hnswshared));
	reltuples = table_index_build_scan(heapRel, indexRel, indexInfo,
								   true, progress, BuildCallback,
								   (void *) &buildstate, scan);

	/* Record statistics */
	SpinLockAcquire(&hnswshared->mutex);
	hnswshared->nparticipantsdone++;
	hnswshared->reltuples += reltuples;
	SpinLockRelease(&hnswshared->mutex);

	/* Log statistics */
	if (progress)
		ereport(DEBUG1, (errmsg("leader processed " INT64_FORMAT " tuples", (int64) reltuples)));
	else
		ereport(DEBUG1, (errmsg("worker processed " INT64_FORMAT " tuples", (int64) reltuples)));

	/* Notify leader */
	ConditionVariableSignal(&hnswshared->workersdonecv);
	FreeBuildState(&buildstate);
}

/*
 * Perform work within a launched parallel process
 */
void
HnswParallelBuildMain(dsm_segment *seg, shm_toc *toc)
{
	char	   *sharedquery;
	HnswShared *hnswshared;
	char	   *hnswarea;
	Relation	heapRel;
	Relation	indexRel;
	LOCKMODE	heapLockmode;
	LOCKMODE	indexLockmode;
	char	   *samplingTidsArea = NULL;

	/* Set debug_query_string for individual workers first */
	sharedquery = shm_toc_lookup(toc, PARALLEL_KEY_QUERY_TEXT, true);
	debug_query_string = sharedquery;

	/* Report the query string from leader */
	pgstat_report_activity(STATE_RUNNING, debug_query_string);

	/* Look up shared state */
	hnswshared = shm_toc_lookup(toc, PARALLEL_KEY_HNSW_SHARED, false);

	/* Open relations using lock modes known to be obtained by index.c */
	if (!hnswshared->isconcurrent)
	{
		heapLockmode = ShareLock;
		indexLockmode = AccessExclusiveLock;
	}
	else
	{
		heapLockmode = ShareUpdateExclusiveLock;
		indexLockmode = RowExclusiveLock;
	}

	/* Open relations within worker */
	heapRel = table_open(hnswshared->heaprelid, heapLockmode);
	indexRel = index_open(hnswshared->indexrelid, indexLockmode);

	hnswarea = shm_toc_lookup(toc, PARALLEL_KEY_HNSW_AREA, false);

	/* Look up sampled heap TIDs shared by the leader. */
	if (HnswGetUseLsg(indexRel))
		samplingTidsArea = shm_toc_lookup(toc, PARALLEL_KEY_HNSW_SAMPLING_TIDS, false);

	/* Perform inserts */
	HnswParallelScanAndInsert(heapRel, indexRel, hnswshared, hnswarea,
						  false, samplingTidsArea);

	/* Close relations within worker */
	index_close(indexRel, indexLockmode);
	table_close(heapRel, heapLockmode);
}

/*
 * End parallel build
 */
static void
HnswEndParallel(HnswLeader * hnswleader)
{
	/* Shutdown worker processes */
	WaitForParallelWorkersToFinish(hnswleader->pcxt);

	/* Free last reference to MVCC snapshot, if one was used */
	if (IsMVCCSnapshot(hnswleader->snapshot))
		UnregisterSnapshot(hnswleader->snapshot);
	DestroyParallelContext(hnswleader->pcxt);
	ExitParallelMode();
}

/*
 * Return size of shared memory required for parallel index build
 */
static Size
ParallelEstimateShared(Relation heap, Snapshot snapshot)
{
	return add_size(BUFFERALIGN(sizeof(HnswShared)), table_parallelscan_estimate(heap, snapshot));
}

/*
 * Within leader, participate as a parallel worker
 */
static void
HnswLeaderParticipateAsWorker(HnswBuildState * buildstate)
{
	HnswLeader *hnswleader = buildstate->hnswleader;

	/* Perform work common to all participants */
	HnswParallelScanAndInsert(buildstate->heap, buildstate->index,
						  hnswleader->hnswshared, hnswleader->hnswarea,
						  true, hnswleader->samplingTidsArea);
}

/*
 * Begin parallel build
 */
static void
HnswBeginParallel(HnswBuildState * buildstate, bool isconcurrent, int request)
{
	ParallelContext *pcxt;
	Snapshot	snapshot;
	Size		esthnswshared;
	Size		esthnswarea;
	Size		estother;
	Size		samplingSize = 0;
	HnswShared *hnswshared;
	char	   *hnswarea;
	HnswLeader *hnswleader = (HnswLeader *) palloc0(sizeof(HnswLeader));
	bool		leaderparticipates = true;
	int			querylen;

#ifdef DISABLE_LEADER_PARTICIPATION
	leaderparticipates = false;
#endif

	/* Enter parallel mode and create context */
	EnterParallelMode();
	Assert(request > 0);
	pcxt = CreateParallelContext("vector", "HnswParallelBuildMain", request);

	/* Get snapshot for table scan */
	if (!isconcurrent)
		snapshot = SnapshotAny;
	else
		snapshot = RegisterSnapshot(GetTransactionSnapshot());

	/* Estimate size of workspaces */
	esthnswshared = ParallelEstimateShared(buildstate->heap, snapshot);
	shm_toc_estimate_chunk(&pcxt->estimator, esthnswshared);

	/* Leave space for other objects in shared memory */
	/* Docker has a default limit of 64 MB for shm_size */
	/* which happens to be the default value of maintenance_work_mem */
	esthnswarea = maintenance_work_mem * 1024L;
	estother = 3 * 1024 * 1024;
	if (esthnswarea > estother)
		esthnswarea -= estother;

	shm_toc_estimate_chunk(&pcxt->estimator, esthnswarea);
	shm_toc_estimate_keys(&pcxt->estimator, 2);

	if (buildstate->support.useLsg)
	{
		samplingSize = mul_size(buildstate->sampleCount, sizeof(ItemPointerData));
		shm_toc_estimate_chunk(&pcxt->estimator, samplingSize);
		shm_toc_estimate_keys(&pcxt->estimator, 1);
	}

	/* Finally, estimate PARALLEL_KEY_QUERY_TEXT space */
	if (debug_query_string)
	{
		querylen = strlen(debug_query_string);
		shm_toc_estimate_chunk(&pcxt->estimator, querylen + 1);
		shm_toc_estimate_keys(&pcxt->estimator, 1);
	}
	else
		querylen = 0;			/* keep compiler quiet */

	/* Everyone's had a chance to ask for space, so now create the DSM */
	InitializeParallelDSM(pcxt);

	/* If no DSM segment was available, back out (do serial build) */
	if (pcxt->seg == NULL)
	{
		if (IsMVCCSnapshot(snapshot))
			UnregisterSnapshot(snapshot);
		DestroyParallelContext(pcxt);
		ExitParallelMode();
		return;
	}

	/* Store shared build state, for which we reserved space */
	hnswshared = (HnswShared *) shm_toc_allocate(pcxt->toc, esthnswshared);
	/* Initialize immutable state */
	hnswshared->heaprelid = RelationGetRelid(buildstate->heap);
	hnswshared->indexrelid = RelationGetRelid(buildstate->index);
	hnswshared->isconcurrent = isconcurrent;
	ConditionVariableInit(&hnswshared->workersdonecv);
	SpinLockInit(&hnswshared->mutex);
	/* Initialize mutable state */
	hnswshared->nparticipantsdone = 0;
	hnswshared->reltuples = 0;
	hnswshared->samplingTidCount = 0;
	table_parallelscan_initialize(buildstate->heap,
								  ParallelTableScanFromHnswShared(hnswshared),
								  snapshot);

	hnswarea = (char *) shm_toc_allocate(pcxt->toc, esthnswarea);
	/* Report less than allocated so never fails */
	InitGraph(&hnswshared->graphData, hnswarea, esthnswarea - 1024 * 1024);

	/*
	 * Avoid base address for relptr for Postgres < 14.5
	 * https://github.com/postgres/postgres/commit/7201cd18627afc64850537806da7f22150d1a83b
	 */
#if PG_VERSION_NUM < 140005
	hnswshared->graphData.memoryUsed += MAXALIGN(1);
#endif

	shm_toc_insert(pcxt->toc, PARALLEL_KEY_HNSW_SHARED, hnswshared);
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_HNSW_AREA, hnswarea);

	if (buildstate->support.useLsg)
	{
		hnswleader->samplingTidsArea = shm_toc_allocate(pcxt->toc, samplingSize);
		memcpy(hnswleader->samplingTidsArea, buildstate->reservoirTids, samplingSize);
		shm_toc_insert(pcxt->toc, PARALLEL_KEY_HNSW_SAMPLING_TIDS,
					   hnswleader->samplingTidsArea);
		hnswshared->samplingTidCount = buildstate->sampleCount;

		InsertSamplingNodesToSharedGraph(buildstate, hnswshared, hnswarea);
	}

	/* Store query string for workers */
	if (debug_query_string)
	{
		char	   *sharedquery;

		sharedquery = (char *) shm_toc_allocate(pcxt->toc, querylen + 1);
		memcpy(sharedquery, debug_query_string, querylen + 1);
		shm_toc_insert(pcxt->toc, PARALLEL_KEY_QUERY_TEXT, sharedquery);
	}

	/* Launch workers, saving status for leader/caller */
	LaunchParallelWorkers(pcxt);
	hnswleader->pcxt = pcxt;
	hnswleader->nparticipanttuplesorts = pcxt->nworkers_launched;
	if (leaderparticipates)
		hnswleader->nparticipanttuplesorts++;
	hnswleader->hnswshared = hnswshared;
	hnswleader->snapshot = snapshot;
	hnswleader->hnswarea = hnswarea;

	/* If no workers were successfully launched, back out (do serial build) */
	if (pcxt->nworkers_launched == 0)
	{
		HnswEndParallel(hnswleader);
		return;
	}

	/* Log participants */
	ereport(DEBUG1, (errmsg("using %d parallel workers", pcxt->nworkers_launched)));

	/* Save leader state now that it's clear build will be parallel */
	buildstate->hnswleader = hnswleader;

	/* Join heap scan ourselves */
	if (leaderparticipates)
		HnswLeaderParticipateAsWorker(buildstate);

	/* Wait for all launched workers */
	WaitForParallelWorkersToAttach(pcxt);
}

/*
 * Compute parallel workers
 */
static int
ComputeParallelWorkers(Relation heap, Relation index)
{
	int			parallel_workers;

	/* Make sure it's safe to use parallel workers */
	parallel_workers = plan_create_index_workers(RelationGetRelid(heap), RelationGetRelid(index));
	if (parallel_workers == 0)
		return 0;

	/* Use parallel_workers storage parameter on table if set */
	parallel_workers = RelationGetParallelWorkers(heap, -1);
	if (parallel_workers != -1)
		return Min(parallel_workers, max_parallel_maintenance_workers);

	return max_parallel_maintenance_workers;
}

/*
 * Build graph
 */
static void
BuildGraph(HnswBuildState * buildstate, ForkNumber forkNum)
{
	int			parallel_workers = 0;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_HNSW_PHASE_LOAD);

	/* Calculate parallel workers */
	if (buildstate->heap != NULL)
		parallel_workers = ComputeParallelWorkers(buildstate->heap, buildstate->index);

	/* Leader performs LSG sampling before starting parallel build */
	if (buildstate->support.useLsg && buildstate->heap != NULL)
		BuildSamplingLayer(buildstate);

	/* Add tuples to graph */
	if (buildstate->heap != NULL)
	{
		if (parallel_workers > 0)
			HnswBeginParallel(buildstate, buildstate->indexInfo->ii_Concurrent, parallel_workers);

		if (buildstate->hnswleader)
			buildstate->reltuples = ParallelHeapScan(buildstate);
		else
		{
			if (buildstate->support.useLsg)
			{
				InsertSamplingNodesToMainGraph(buildstate);
				BuildLsgSamplingGraph(buildstate);
				SetLsgEntryPoint(buildstate);
			}
			buildstate->reltuples = table_index_build_scan(buildstate->heap, buildstate->index, buildstate->indexInfo,
														   true, true, BuildCallback, (void *) buildstate, NULL);
		}
		buildstate->indtuples = buildstate->graph->indtuples;
	}

	/* Flush pages */
	if (!buildstate->graph->flushed)
		FlushPages(buildstate);

	/* End parallel build */
	if (buildstate->hnswleader)
		HnswEndParallel(buildstate->hnswleader);
}

/*
 * Build the index
 */
static void
BuildIndex(Relation heap, Relation index, IndexInfo *indexInfo,
		   HnswBuildState * buildstate, ForkNumber forkNum)
{
#ifdef HNSW_MEMORY
	SeedRandom(42);
#endif

	InitBuildState(buildstate, heap, index, indexInfo, forkNum);

	BuildGraph(buildstate, forkNum);

	if (RelationNeedsWAL(index) || forkNum == INIT_FORKNUM)
		log_newpage_range(index, forkNum, 0, RelationGetNumberOfBlocksInFork(index, forkNum), true);

	FreeBuildState(buildstate);
}

/*
 * Build the index for a logged table
 */
IndexBuildResult *
hnswbuild(Relation heap, Relation index, IndexInfo *indexInfo)
{
	IndexBuildResult *result;
	HnswBuildState buildstate;

	BuildIndex(heap, index, indexInfo, &buildstate, MAIN_FORKNUM);

	result = (IndexBuildResult *) palloc(sizeof(IndexBuildResult));
	result->heap_tuples = buildstate.reltuples;
	result->index_tuples = buildstate.indtuples;

	return result;
}

/*
 * Build the index for an unlogged table
 */
void
hnswbuildempty(Relation index)
{
	IndexInfo  *indexInfo = BuildIndexInfo(index);
	HnswBuildState buildstate;

	BuildIndex(NULL, index, indexInfo, &buildstate, INIT_FORKNUM);
}
