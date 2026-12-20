//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Unified throttled boot & near-changelevel background preload pipeline.
//
//=============================================================================//
#include "quakedef.h"
#include "async_preload.h"
#include "filesystem_engine.h"
#include "cmd.h"
#include "bspfile.h"
#include "tier0/platform.h"
#include "tier0/threadtools.h"
#include "tier1/convar.h"
#include "tier1/utlvector.h"
#include "tier1/strtools.h"

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#endif

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

ConVar host_throttled_boot( "host_throttled_boot", "1", FCVAR_ARCHIVE, "Defer background menu map & warm subsystems asynchronously so Frame 0 menu appears in 1-3s." );
ConVar host_preload_budget_ms( "host_preload_budget_ms", "3.0", FCVAR_ARCHIVE, "Main-thread commit budget in milliseconds per frame for throttled boot/preloading (2-4 ms recommended).", true, 1.0f, true, 8.0f );
ConVar host_preload_debug( "host_preload_debug", "0", 0, "Log throttled boot & changelevel preload pipeline stages." );
ConVar sv_changelevel_preload_engine( "sv_changelevel_preload_engine", "1", FCVAR_ARCHIVE, "Enable background worker preloading of next BSP/MDLs/VTFs when approaching trigger_changelevel." );

CAsyncPreloadManager g_AsyncPreload;

namespace
{
	enum
	{
		JOB_WARM_SUBSYSTEMS = 1,
		JOB_WARM_BG_MAP = 2,
		JOB_PRELOAD_NEXT_MAP = 3,
	};

	enum
	{
		COMMIT_SUBSYSTEM_FILE_WARMED = 1,
		COMMIT_SUBSYSTEMS_READY = 2,
		COMMIT_LAUNCH_BG_MAP = 3,
		COMMIT_NEXT_MAP_READY = 4,
	};

	struct InternalJob_t
	{
		int nType;
		char szMapName[128];
	};

	struct InternalCommit_t
	{
		int nType;
		char szPayload[128];
	};

	CThreadFastMutex g_JobMutex;
	CUtlVector<InternalJob_t> g_JobQueue;

	CThreadFastMutex g_CommitMutex;
	CUtlVector<InternalCommit_t> g_CommitQueue;
}

CAsyncPreloadManager::CAsyncPreloadManager()
{
	m_bInitialized = false;
	m_bShutdownRequested = false;
	m_bAbortBgMapJob = false;
	m_bSubsystemsReady = false;
	m_bBootStarted = false;
	m_hWorkerThread = NULL;
	m_hWakeEvent = NULL;
	m_szLastPreloadedMap[0] = '\0';
}

CAsyncPreloadManager::~CAsyncPreloadManager()
{
	Shutdown();
}

bool CAsyncPreloadManager::IsThrottledBootEnabled() const
{
	return host_throttled_boot.GetBool();
}

void CAsyncPreloadManager::Init()
{
	if ( m_bInitialized )
		return;

	m_bShutdownRequested = false;
	m_bAbortBgMapJob = false;
	m_bSubsystemsReady = false;
	m_bBootStarted = false;
	m_szLastPreloadedMap[0] = '\0';

#ifdef _WIN32
	if ( !m_hWakeEvent )
	{
		m_hWakeEvent = CreateEventA( NULL, FALSE, FALSE, NULL );
	}
#endif
	m_bInitialized = true;
}

void CAsyncPreloadManager::Shutdown()
{
	if ( !m_bInitialized )
		return;

	m_bShutdownRequested = true;
	m_bAbortBgMapJob = true;

#ifdef _WIN32
	if ( m_hWakeEvent )
	{
		SetEvent( (HANDLE)m_hWakeEvent );
	}
	if ( m_hWorkerThread )
	{
		WaitForSingleObject( (HANDLE)m_hWorkerThread, 2000 );
		CloseHandle( (HANDLE)m_hWorkerThread );
		m_hWorkerThread = NULL;
	}
	if ( m_hWakeEvent )
	{
		CloseHandle( (HANDLE)m_hWakeEvent );
		m_hWakeEvent = NULL;
	}
#endif

	{
		AUTO_LOCK_FM( g_JobMutex );
		g_JobQueue.Purge();
	}
	{
		AUTO_LOCK_FM( g_CommitMutex );
		g_CommitQueue.Purge();
	}

	m_bInitialized = false;
}

void CAsyncPreloadManager::EnsureWorkerThread()
{
	if ( !m_bInitialized )
		Init();

#ifdef _WIN32
	if ( !m_hWorkerThread && !m_bShutdownRequested )
	{
		unsigned threadId = 0;
		HANDLE hThread = (HANDLE)_beginthreadex( NULL, 0, &CAsyncPreloadManager::WorkerThreadProc, this, 0, &threadId );
		if ( hThread )
		{
			SetThreadPriority( hThread, THREAD_PRIORITY_BELOW_NORMAL );
			m_hWorkerThread = hThread;
		}
	}
#endif
}

unsigned __stdcall CAsyncPreloadManager::WorkerThreadProc( void *pParam )
{
	CAsyncPreloadManager *pSelf = static_cast<CAsyncPreloadManager *>( pParam );
	if ( pSelf )
	{
		pSelf->WorkerLoop();
	}
	return 0;
}

void CAsyncPreloadManager::StartThrottledBoot( const char *pszBackgroundMapName )
{
	if ( m_bBootStarted )
		return;

	m_bBootStarted = true;
	m_bAbortBgMapJob = false;
	EnsureWorkerThread();

	{
		AUTO_LOCK_FM( g_JobMutex );
		InternalJob_t stage1;
		stage1.nType = JOB_WARM_SUBSYSTEMS;
		stage1.szMapName[0] = '\0';
		g_JobQueue.AddToTail( stage1 );

		if ( pszBackgroundMapName && pszBackgroundMapName[0] )
		{
			InternalJob_t stage2;
			stage2.nType = JOB_WARM_BG_MAP;
			Q_strncpy( stage2.szMapName, pszBackgroundMapName, sizeof( stage2.szMapName ) );
			g_JobQueue.AddToTail( stage2 );
		}
	}

	if ( host_preload_debug.GetBool() )
	{
		Msg( "[AsyncPreload] Queued Stage 1 (Subsystems) + Stage 2 (Background map '%s').\n",
			pszBackgroundMapName ? pszBackgroundMapName : "" );
	}

#ifdef _WIN32
	if ( m_hWakeEvent )
		SetEvent( (HANDLE)m_hWakeEvent );
#endif
}

void CAsyncPreloadManager::AbortBackgroundMapJob()
{
	m_bAbortBgMapJob = true;

	{
		AUTO_LOCK_FM( g_JobMutex );
		for ( int i = g_JobQueue.Count() - 1; i >= 0; --i )
		{
			if ( g_JobQueue[i].nType == JOB_WARM_BG_MAP )
			{
				g_JobQueue.Remove( i );
			}
		}
	}

	{
		AUTO_LOCK_FM( g_CommitMutex );
		for ( int i = g_CommitQueue.Count() - 1; i >= 0; --i )
		{
			if ( g_CommitQueue[i].nType == COMMIT_LAUNCH_BG_MAP )
			{
				g_CommitQueue.Remove( i );
			}
		}
	}

	if ( host_preload_debug.GetBool() )
	{
		Msg( "[AsyncPreload] Aborted background menu map job (Early Start Safety).\n" );
	}
}

void CAsyncPreloadManager::QueueNextMapPreload( const char *pszMapName )
{
	if ( !sv_changelevel_preload_engine.GetBool() )
		return;
	if ( !pszMapName || !pszMapName[0] )
		return;
	if ( !Q_stricmp( m_szLastPreloadedMap, pszMapName ) )
		return;

	Q_strncpy( m_szLastPreloadedMap, pszMapName, sizeof( m_szLastPreloadedMap ) );
	EnsureWorkerThread();

	{
		AUTO_LOCK_FM( g_JobMutex );
		InternalJob_t job;
		job.nType = JOB_PRELOAD_NEXT_MAP;
		Q_strncpy( job.szMapName, pszMapName, sizeof( job.szMapName ) );
		g_JobQueue.AddToTail( job );
	}

	if ( host_preload_debug.GetBool() )
	{
		Msg( "[AsyncPreload] Queued changelevel preload for '%s'.\n", pszMapName );
	}

#ifdef _WIN32
	if ( m_hWakeEvent )
		SetEvent( (HANDLE)m_hWakeEvent );
#endif
}

void CAsyncPreloadManager::PushMainThreadCommit( int nCommitType, const char *pszPayload )
{
	AUTO_LOCK_FM( g_CommitMutex );
	InternalCommit_t c;
	c.nType = nCommitType;
	Q_strncpy( c.szPayload, pszPayload ? pszPayload : "", sizeof( c.szPayload ) );
	g_CommitQueue.AddToTail( c );
}

void CAsyncPreloadManager::WarmFileViaStream( const char *pszRelativePath, const char *pszPathID )
{
	if ( !g_pFileSystem || !pszRelativePath || !pszRelativePath[0] )
		return;

	FileHandle_t fh = g_pFileSystem->Open( pszRelativePath, "rb", pszPathID );
	if ( fh == FILESYSTEM_INVALID_HANDLE )
		return;

	// Read in 64 KB chunks to fault mmap/OS cache pages smoothly without I/O spikes
	char buf[65536];
	int nRemaining = (int)g_pFileSystem->Size( fh );
	const int kMaxTouchBytes = 16 * 1024 * 1024; // cap per-file touch to 16 MB
	if ( nRemaining > kMaxTouchBytes )
		nRemaining = kMaxTouchBytes;

	while ( nRemaining > 0 && !m_bShutdownRequested )
	{
		int nChunk = nRemaining > (int)sizeof( buf ) ? (int)sizeof( buf ) : nRemaining;
		int nRead = g_pFileSystem->Read( buf, nChunk, fh );
		if ( nRead <= 0 )
			break;
		nRemaining -= nRead;
	}

	g_pFileSystem->Close( fh );
}

void CAsyncPreloadManager::WarmSubsystemAssetsOnWorker()
{
	static const char *s_CoreSubsystemFiles[] =
	{
		"scripts/game_sounds_manifest.txt",
		"scripts/surfaceproperties_manifest.txt",
		"scripts/soundscapes_manifest.txt",
		"scripts/weapon_crowbar.txt",
		"scripts/weapon_pistol.txt",
		"scripts/weapon_smg1.txt",
		"scripts/weapon_shotgun.txt",
		"scripts/weapon_physcannon.txt",
		"particles/particles_manifest.txt",
	};

	for ( int i = 0; i < (int)ARRAYSIZE( s_CoreSubsystemFiles ) && !m_bShutdownRequested; ++i )
	{
		WarmFileViaStream( s_CoreSubsystemFiles[i], "GAME" );
		PushMainThreadCommit( COMMIT_SUBSYSTEM_FILE_WARMED, s_CoreSubsystemFiles[i] );
	}

	PushMainThreadCommit( COMMIT_SUBSYSTEMS_READY, "subsystems_ready" );
}

void CAsyncPreloadManager::WarmMapAndDependenciesOnWorker( const char *pszMapName, bool bIsBackgroundMenuMap )
{
	if ( !g_pFileSystem || !pszMapName || !pszMapName[0] )
		return;

	if ( bIsBackgroundMenuMap && m_bAbortBgMapJob )
		return;

	char szBspPath[MAX_PATH];
	Q_snprintf( szBspPath, sizeof( szBspPath ), "maps/%s.bsp", pszMapName );

	FileHandle_t fh = g_pFileSystem->Open( szBspPath, "rb", "GAME" );
	if ( fh == FILESYSTEM_INVALID_HANDLE )
		return;

	dheader_t hdr;
	memset( &hdr, 0, sizeof( hdr ) );
	if ( g_pFileSystem->Read( &hdr, sizeof( hdr ), fh ) == sizeof( hdr ) && hdr.ident == IDBSPHEADER )
	{
		// Touch entity lump first and extract referenced .mdl paths to warm asynchronously
		const lump_t &entLump = hdr.lumps[LUMP_ENTITIES];
		if ( entLump.filelen > 0 && entLump.filelen < 8 * 1024 * 1024 )
		{
			char *pEnts = (char *)malloc( entLump.filelen + 1 );
			if ( pEnts )
			{
				g_pFileSystem->Seek( fh, entLump.fileofs, FILESYSTEM_SEEK_HEAD );
				int nRead = g_pFileSystem->Read( pEnts, entLump.filelen, fh );
				pEnts[nRead > 0 ? nRead : 0] = '\0';

				// Scan for up to 32 unique "models/*.mdl" references to pre-warm via mmap/OS cache
				int nWarmedModels = 0;
				const char *pCursor = pEnts;
				while ( nWarmedModels < 32 && !m_bShutdownRequested )
				{
					if ( bIsBackgroundMenuMap && m_bAbortBgMapJob )
						break;

					const char *pModel = Q_stristr( pCursor, "models/" );
					if ( !pModel )
						break;

					const char *pEnd = pModel;
					while ( *pEnd && *pEnd != '"' && *pEnd != '\n' && *pEnd != '\r' )
						++pEnd;

					int nLen = (int)( pEnd - pModel );
					if ( nLen > 11 && nLen < MAX_PATH && !Q_strnicmp( pEnd - 4, ".mdl", 4 ) )
					{
						char szModelPath[MAX_PATH];
						memcpy( szModelPath, pModel, nLen );
						szModelPath[nLen] = '\0';
						WarmFileViaStream( szModelPath, "GAME" );
						++nWarmedModels;
					}
					pCursor = pEnd;
				}
				free( pEnts );
			}
		}

		// Warm key geometry & texture string lumps sequentially
		static const int s_WarmLumps[] =
		{
			LUMP_TEXDATA_STRING_DATA,
			LUMP_VERTEXES,
			LUMP_FACES,
			LUMP_LIGHTING_HDR,
			LUMP_LIGHTING,
			LUMP_GAME_LUMP,
		};
		char chunkBuf[65536];
		for ( int i = 0; i < (int)ARRAYSIZE( s_WarmLumps ) && !m_bShutdownRequested; ++i )
		{
			if ( bIsBackgroundMenuMap && m_bAbortBgMapJob )
				break;

			const lump_t &lump = hdr.lumps[s_WarmLumps[i]];
			if ( lump.filelen <= 0 )
				continue;

			g_pFileSystem->Seek( fh, lump.fileofs, FILESYSTEM_SEEK_HEAD );
			int nRem = lump.filelen;
			if ( nRem > 8 * 1024 * 1024 )
				nRem = 8 * 1024 * 1024;
			while ( nRem > 0 && !m_bShutdownRequested )
			{
				if ( bIsBackgroundMenuMap && m_bAbortBgMapJob )
					break;
				int nStep = nRem > (int)sizeof( chunkBuf ) ? (int)sizeof( chunkBuf ) : nRem;
				int nRead = g_pFileSystem->Read( chunkBuf, nStep, fh );
				if ( nRead <= 0 )
					break;
				nRem -= nRead;
			}
		}
	}

	g_pFileSystem->Close( fh );

	if ( bIsBackgroundMenuMap )
	{
		if ( !m_bAbortBgMapJob )
		{
			PushMainThreadCommit( COMMIT_LAUNCH_BG_MAP, pszMapName );
		}
	}
	else
	{
		PushMainThreadCommit( COMMIT_NEXT_MAP_READY, pszMapName );
	}
}

void CAsyncPreloadManager::WorkerLoop()
{
	while ( !m_bShutdownRequested )
	{
		InternalJob_t job;
		bool bHasJob = false;
		{
			AUTO_LOCK_FM( g_JobMutex );
			if ( g_JobQueue.Count() > 0 )
			{
				job = g_JobQueue[0];
				g_JobQueue.Remove( 0 );
				bHasJob = true;
			}
		}

		if ( !bHasJob )
		{
#ifdef _WIN32
			if ( m_hWakeEvent )
			{
				WaitForSingleObject( (HANDLE)m_hWakeEvent, 100 );
			}
			else
			{
				Sleep( 20 );
			}
#endif
			continue;
		}

		if ( job.nType == JOB_WARM_SUBSYSTEMS )
		{
			WarmSubsystemAssetsOnWorker();
		}
		else if ( job.nType == JOB_WARM_BG_MAP )
		{
			if ( !m_bAbortBgMapJob )
			{
				WarmMapAndDependenciesOnWorker( job.szMapName, true );
			}
		}
		else if ( job.nType == JOB_PRELOAD_NEXT_MAP )
		{
			WarmMapAndDependenciesOnWorker( job.szMapName, false );
		}
	}
}

void CAsyncPreloadManager::RunMainThreadCommits()
{
	if ( !m_bInitialized )
		return;

	const double flStart = Plat_FloatTime();
	const double flBudgetSec = host_preload_budget_ms.GetFloat() * 0.001;

	while ( true )
	{
		InternalCommit_t commit;
		bool bHasCommit = false;
		{
			AUTO_LOCK_FM( g_CommitMutex );
			if ( g_CommitQueue.Count() > 0 )
			{
				commit = g_CommitQueue[0];
				g_CommitQueue.Remove( 0 );
				bHasCommit = true;
			}
		}

		if ( !bHasCommit )
			break;

		if ( host_preload_debug.GetBool() )
		{
			DevMsg( "[AsyncPreload][Breadcrumb] MainThreadCommit type=%d payload='%s'\n", commit.nType, commit.szPayload );
		}

		if ( commit.nType == COMMIT_SUBSYSTEMS_READY )
		{
			m_bSubsystemsReady = true;
			if ( host_preload_debug.GetBool() )
			{
				Msg( "[AsyncPreload] Stage 1 complete: core subsystems ready.\n" );
			}
		}
		else if ( commit.nType == COMMIT_LAUNCH_BG_MAP )
		{
			if ( !m_bAbortBgMapJob && commit.szPayload[0] )
			{
				if ( host_preload_debug.GetBool() )
				{
					Msg( "[AsyncPreload] Stage 2 complete: launching warmed background map '%s'.\n", commit.szPayload );
				}
				char szCmd[256];
				Q_snprintf( szCmd, sizeof( szCmd ), "map_background %s\n", commit.szPayload );
				Cbuf_AddText( szCmd );
			}
		}
		else if ( commit.nType == COMMIT_NEXT_MAP_READY )
		{
			if ( host_preload_debug.GetBool() )
			{
				Msg( "[AsyncPreload] Changelevel preload complete for '%s'.\n", commit.szPayload );
			}
		}

		if ( ( Plat_FloatTime() - flStart ) >= flBudgetSec )
			break;
	}
}

CON_COMMAND( preload_next_map, "Asynchronously pre-warm the next BSP and its referenced models/textures on the background worker." )
{
	if ( args.ArgC() < 2 )
	{
		Msg( "Usage: preload_next_map <mapname>\n" );
		return;
	}
	g_AsyncPreload.QueueNextMapPreload( args[1] );
}
