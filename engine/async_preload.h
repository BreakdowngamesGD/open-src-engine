//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Unified throttled boot & near-changelevel background preload pipeline.
//
//=============================================================================//
#ifndef ENGINE_ASYNC_PRELOAD_H
#define ENGINE_ASYNC_PRELOAD_H
#ifdef _WIN32
#pragma once
#endif

class CAsyncPreloadManager
{
public:
	CAsyncPreloadManager();
	~CAsyncPreloadManager();

	void Init();
	void Shutdown();

	// Stage 0 -> 1 -> 2: Enqueue throttled startup warmup + deferred background menu map
	void StartThrottledBoot( const char *pszBackgroundMapName );

	// Early Start Safety: abort only the deferred background menu map job
	// while letting Stage 1 subsystem commits finish cleanly.
	void AbortBackgroundMapJob();

	// Near-end-of-BSP preload (triggered by trigger_changelevel proximity or preload_next_map)
	void QueueNextMapPreload( const char *pszMapName );

	// Called once per frame on the main thread (strictly capped to host_preload_budget_ms)
	void RunMainThreadCommits();

	bool IsThrottledBootEnabled() const;
	bool AreSubsystemsReady() const { return m_bSubsystemsReady; }

private:
	void EnsureWorkerThread();
	void WorkerLoop();
	static unsigned __stdcall WorkerThreadProc( void *pParam );

	void WarmFileViaStream( const char *pszRelativePath, const char *pszPathID );
	void WarmSubsystemAssetsOnWorker();
	void WarmMapAndDependenciesOnWorker( const char *pszMapName, bool bIsBackgroundMenuMap );
	void PushMainThreadCommit( int nCommitType, const char *pszPayload );

	struct WorkerJob_t
	{
		int nType; // 1 = subsystems, 2 = background map, 3 = next map preload
		char szMapName[128];
	};

	struct MainThreadCommit_t
	{
		int nType; // 1 = subsystem ready, 2 = launch background map, 3 = next map ready
		char szPayload[128];
	};

	volatile bool m_bInitialized;
	volatile bool m_bShutdownRequested;
	volatile bool m_bAbortBgMapJob;
	volatile bool m_bSubsystemsReady;
	volatile bool m_bBootStarted;

	void *m_hWorkerThread;
	void *m_hWakeEvent;

	char m_szLastPreloadedMap[128];
};

extern CAsyncPreloadManager g_AsyncPreload;

#endif // ENGINE_ASYNC_PRELOAD_H
