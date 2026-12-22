/*
masterlist.c - multi-master list
Copyright (C) 2018 mittorn

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/
#include <time.h>
#include "common.h"
#include "netchan.h"
#include "net_ws.h"
#include "server.h"
#include "client.h"

typedef struct master_s
{
	struct master_s *next;
	qboolean sent; // TODO: get rid of this internal state
	qboolean save;
	qboolean v6only;
	qboolean gs;
	string address;
	netadr_t adr; // temporary, rewritten after each send

	uint heartbeat_challenge;
	double last_heartbeat;

	double resolve_time;
	unsigned int resolve_failures;

	// GoldSrc masters answer in batches, see NET_MasterQueryNextPage
	int pages;
	netadr_t last_seed;
	qboolean paging;     // the next batch was requested and did not arrive yet
	double page_deadline;

	// the next batch is sent a bit later, see NET_MasterFrame
	qboolean page_pending;
	double page_send_time;
	netadr_t page_seed;

	// answers of this refresh, shown by listmasters
	uint replies;
	uint received;
} master_t;

typedef struct masterstatic_s
{
	struct masterstatic_s *next;
	qboolean save;
	qboolean in_flight;
	qboolean fallback_pending;
	qboolean using_fallback;
	qboolean removed;
	qboolean cache_replayed;
	double next_query;
	char base[];
} masterstatic_t;

static struct masterlist_s
{
	master_t *head, *tail;
	masterstatic_t *static_head, *static_tail;
	qboolean modified;
	string filter; // filter of the last NET_MasterBeginRefresh, reused to ask for the next batch

	// GoldSrc (Steam) masters drop clients that ask too often, see NET_MasterBeginRefresh
	qboolean gs_queried;
	qboolean gs_skip;
	double gs_last_query;
} ml;

static CVAR_DEFINE_AUTO( sv_verbose_heartbeats, "0", 0, "print every heartbeat to console" );
static CVAR_DEFINE_AUTO( cl_master_interval, "30", FCVAR_ARCHIVE, "minimum seconds between two requests to GoldSrc masterservers. Refreshing sooner shows the servers found last time instead (0 = no limit)" );
static CVAR_DEFINE_AUTO( cl_master_pages, "30", FCVAR_ARCHIVE, "how many batches (about 230 servers each) to request from every GoldSrc masterserver, 1 asks only the first one" );

#define HEARTBEAT_SECONDS               ((sv_nat.value > 0.0f) ? 60.0f : 300.0f) // 1 or 5 minutes
#define RESOLVE_EXPIRE_SECONDS          (60.0f)  // positive cache: 1 minute
#define MASTER_DNS_RETRY_FIRST           3.0
#define MASTER_DNS_RETRY_MAX             60.0
#define MASTER_GOLDSRC_FALLBACK          "ms.varq.net:27010"
#define MASTER_PAGE_TIMEOUT             2.0      // seconds to wait for the next batch before giving up on it
#define MASTER_PAGE_DELAY               0.25     // seconds between two batch requests, masters ignore clients that ask in a burst
#define MASTER_FIRST_SEED               "0.0.0.0:0"
#define MASTER_STATIC_DEFAULT           "http://xash.su/server-list"
#define MASTER_STATIC_MIRROR            "https://raw.githubusercontent.com/FWGS/server-list/gh-pages"
#define MASTER_STATIC_INTERVAL          15.0
#define MASTER_STATIC_MAX_SIZE          (1024 * 1024)
#define MASTER_STATIC_MAXAGE            (7 * 24 * 3600)

static int NET_LoadMastersVDF( const char *name );

static size_t NET_BuildMasterServerScanRequest( char *buf, size_t size, uint32_t key, qboolean nat, const char *filter, connprotocol_t proto, const char *seed )
{
	// TODO: region
	// layout: '1', region, "<seed ip:port>", 0, "<filter>", 0
	// seed is 0.0.0.0:0 for the first batch, or the last server received for the next one
	size_t seed_len, header;

	if( !seed )
		seed = MASTER_FIRST_SEED;

	seed_len = Q_strlen( seed );
	header = 2 + seed_len + 1; // two header bytes, seed and its terminator

	if( header + 2 >= size )
		return 0;

	buf[0] = A2M_SCAN_REQUEST[0];
	buf[1] = A2M_SCAN_REQUEST[1];
	memcpy( buf + 2, seed, seed_len + 1 );

	char *info = buf + header;
	size_t remaining = size - header - 1;

	Q_strncpy( info, filter, remaining );

	Info_SetValueForKey( info, "gamedir", GI->gamefolder, remaining );

	if( proto != PROTO_GOLDSRC )
	{
		char temp[32];

		// let master know about client version
		Info_SetValueForKey( info, "clver", XASH_VERSION, remaining );
		Info_SetValueForKey( info, "nat", nat ? "1" : "0", remaining );
		Info_SetValueForKey( info, "commit", g_buildcommit, remaining );
		Info_SetValueForKey( info, "branch", g_buildbranch, remaining );
		Info_SetValueForKey( info, "os", Q_buildos(), remaining );
		Info_SetValueForKey( info, "arch", Q_buildarch(), remaining );

		Q_snprintf( temp, sizeof( temp ), "%d", Q_buildnum() );
		Info_SetValueForKey( info, "buildnum", temp, remaining );

		Q_snprintf( temp, sizeof( temp ), "%x", key );
		Info_SetValueForKey( info, "key", temp, remaining );
	}

	return header + 1 + Q_strlen( info );
}

/*
========================
NET_GetMasterHostByName
========================
*/
static net_gai_state_t NET_GetMasterHostByName( master_t *m )
{
	if( host.realtime < m->resolve_time )
		return m->adr.type ? NET_EAI_OK : NET_EAI_NONAME;

	m->adr.type = 0;

	net_gai_state_t res = NET_StringToAdrNB( m->address, &m->adr, m->v6only );

	if( res == NET_EAI_OK )
	{
		m->resolve_failures = 0;
		m->resolve_time = host.realtime + RESOLVE_EXPIRE_SECONDS;
		return res;
	}

	if( res == NET_EAI_NONAME )
	{
		// Back off on persistent DNS failures. A temporarily offline phone can
		// still recover during a refresh, without flooding the console.
		if( !m->resolve_failures )
			Con_Reportf( "Can't resolve adr: %s (will retry)\n", m->address );

		if( m->resolve_failures < 6 )
			m->resolve_failures++;
		double retry = MASTER_DNS_RETRY_FIRST * ( 1u << ( m->resolve_failures - 1 ));
		m->resolve_time = host.realtime + ( retry < MASTER_DNS_RETRY_MAX ? retry : MASTER_DNS_RETRY_MAX );
	}

	m->adr.type = 0;
	return res;
}

static void NET_ClearSendState( void )
{
	// reset sent state
	for( master_t *master = ml.head; master; master = master->next )
		master->sent = false;
}

/*
========================
NET_SendToMasters

Send request to all masterservers list
return true if would block
========================
*/
static qboolean NET_SendToMasters( netsrc_t sock, size_t len, const void *data, connprotocol_t proto )
{
	qboolean wait = false;

	for( master_t *master = ml.head; master; master = master->next )
	{
		if( master->gs )
		{
			if( proto != PROTO_GOLDSRC )
				continue;
		}
		else
		{
			if( proto != PROTO_CURRENT )
				continue;
		}

		if( master->sent )
			continue;

		switch( NET_GetMasterHostByName( master ))
		{
		case NET_EAI_AGAIN:
			master->sent = false;
			wait = true;
			break;
		case NET_EAI_NONAME:
			master->sent = true;
			break;
		case NET_EAI_OK:
			master->sent = true;
			NET_SendPacket( sock, len, data, master->adr );
			break;
		}
	}

	return wait;
}

/*
========================
NET_AnnounceToMaster

========================
*/
static void NET_AnnounceToMaster( master_t *m )
{
	sizebuf_t msg;
	char buf[16];

	m->heartbeat_challenge = COM_RandomLong( 0, INT_MAX );

	MSG_Init( &msg, "Master Join", buf, sizeof( buf ));
	MSG_WriteBytes( &msg, S2M_HEARTBEAT, 2 );
	MSG_WriteDword( &msg, m->heartbeat_challenge );

	NET_SendPacket( NS_SERVER, MSG_GetNumBytesWritten( &msg ), MSG_GetData( &msg ), m->adr );

	if( sv_verbose_heartbeats.value )
	{
		Con_Printf( S_NOTE "sent heartbeat to %s (%s, 0x%x)\n",
			m->address, NET_AdrToString( m->adr ), m->heartbeat_challenge );
	}
}

/*
========================
NET_AnnounceToMaster

========================
*/
void NET_MasterClear( void )
{
	for( master_t *m = ml.head; m; m = m->next )
		m->last_heartbeat = MAX_HEARTBEAT;
}

/*
========================
NET_QueryServerByAddress

========================
*/
void NET_QueryServerByAddress( netadr_t adr, connprotocol_t proto )
{
	if( proto == PROTO_GOLDSRC )
	{
#if !XASH_DEDICATED
		CL_ServerQueryTrack( adr );
#endif
		Netchan_OutOfBand( NS_CLIENT, adr, sizeof( A2S_GOLDSRC_INFO ), (const byte *)A2S_GOLDSRC_INFO ); // includes null terminator
	}
	else
		Netchan_OutOfBandPrint( NS_CLIENT, adr, A2A_INFO " %i", PROTOCOL_VERSION );
}

static int NET_ParseMasterStaticBody( const byte *body, size_t size )
{
	char line[1024];
	int offset = 0;
	int count = 0;

	while( Q_memfgets( (byte *)body, size, &offset, line, sizeof( line )) != NULL )
	{
		char token[MAX_TOKEN];
		char *pfile = line;
		qboolean gs;
		netadr_t adr = { 0 };

		pfile = COM_ParseFileSafe( pfile, token, sizeof( token ), PFILE_HASH_AS_COMMENT, NULL, NULL );
		if( !pfile || token[0] == '\0' )
			continue;

		if( !Q_strcmp( token, "ip" ))
			gs = false;
		else if( !Q_strcmp( token, "gs" ))
			gs = true;
		else
			continue;

		pfile = COM_ParseFileSafe( pfile, token, sizeof( token ), PFILE_HASH_AS_COMMENT, NULL, NULL );
		if( !pfile )
			continue;

		if( !NET_StringToAdr( token, &adr ))
		{
			Con_Reportf( S_WARN "masterstatic: can't parse address \"%s\"\n", token );
			continue;
		}

		if( adr.port == 0 )
			adr.port = MSG_BigShort( PORT_SERVER );

		NET_QueryServerByAddress( adr, gs ? PROTO_GOLDSRC : PROTO_CURRENT );
		count++;
	}

	return count;
}

/*
========================
NET_MasterStaticResponse

========================
*/
static void NET_MasterStaticCachePath( const masterstatic_t *ms, char *path, size_t size )
{
	// Files are stored in the current game directory, separately per source.
	Q_snprintf( path, size, "masterstatic_%08x.cache", COM_HashKey( ms->base, 1 << 24 ));
}

static void NET_MasterStaticCacheSave( const masterstatic_t *ms, const byte *data, size_t size )
{
	char path[128], tmp[128];
	uint32_t stamp = (uint32_t)time( NULL );
	byte *buf = Z_Malloc( sizeof( stamp ) + size );

	NET_MasterStaticCachePath( ms, path, sizeof( path ));
	Q_snprintf( tmp, sizeof( tmp ), "%s.tmp", path );
	memcpy( buf, &stamp, sizeof( stamp ));
	memcpy( buf + sizeof( stamp ), data, size );

	if( !FS_WriteFile( tmp, buf, sizeof( stamp ) + size ) ||
		!g_fsapi.Rename( tmp, path ))
	{
		Con_Reportf( S_WARN "masterstatic: could not save %s\n", path );
		g_fsapi.Delete( tmp );
	}

	Mem_Free( buf );
}

static void NET_MasterStaticCacheReplay( masterstatic_t *ms )
{
	char path[128];
	fs_offset_t size = 0;
	uint32_t stamp;
	byte *buf;

	if( ms->cache_replayed )
		return;

	ms->cache_replayed = true;
	NET_MasterStaticCachePath( ms, path, sizeof( path ));
	buf = FS_LoadFile( path, &size, true );
	if( !buf )
		return;

	if( size > (fs_offset_t)sizeof( stamp ) &&
		size <= (fs_offset_t)( MASTER_STATIC_MAX_SIZE + sizeof( stamp )))
	{
		memcpy( &stamp, buf, sizeof( stamp ));
		if( (int64_t)time( NULL ) - (int64_t)stamp <= MASTER_STATIC_MAXAGE )
		{
			NET_Config( true, false );
#if !XASH_DEDICATED
			CL_NotifyServerListResponse();
#endif
			int count = NET_ParseMasterStaticBody( buf + sizeof( stamp ), size - sizeof( stamp ));
			Con_Reportf( "masterstatic: cache %s yielded %d server(s)\n", path, count );
		}
	}

	Mem_Free( buf );
}

static void NET_MasterStaticFailed( masterstatic_t *ms )
{
	// The mirror is the same official published list, not an unrelated master.
	if( !ms->using_fallback && !Q_stricmp( ms->base, MASTER_STATIC_DEFAULT ))
		ms->fallback_pending = true;

	NET_MasterStaticCacheReplay( ms );
}

static void NET_MasterStaticResponse( const char *url, qboolean success, const byte *data, size_t size, void *userdata )
{
	masterstatic_t *ms = (masterstatic_t *)userdata;
	int count = 0;

	if( !ms )
		return;

	ms->in_flight = false;
	if( ms->removed )
	{
		Mem_Free( ms );
		return;
	}

	if( success && data && size && size <= MASTER_STATIC_MAX_SIZE )
	{
		NET_Config( true, false );
#if !XASH_DEDICATED
		CL_NotifyServerListResponse();
#endif
		count = NET_ParseMasterStaticBody( data, size );
	}

	if( count > 0 )
	{
		NET_MasterStaticCacheSave( ms, data, size );
		Con_Reportf( "masterstatic: %s yielded %d server(s)\n", url, count );
	}
	else
	{
		Con_Reportf( "masterstatic: %s returned no usable servers\n", url );
		NET_MasterStaticFailed( ms );
	}
}

static void NET_MasterStaticStart( masterstatic_t *ms, qboolean fallback )
{
	const char *gamedir = GI ? GI->gamefolder : "valve";
	char url[1024];

	ms->using_fallback = fallback;
	ms->next_query = host.realtime + MASTER_STATIC_INTERVAL;
	Q_snprintf( url, sizeof( url ), "%s/v1/servers/%s",
		fallback ? MASTER_STATIC_MIRROR : ms->base, gamedir );

	if( HTTP_GetToMemory( url, NET_MasterStaticResponse, ms ))
		ms->in_flight = true;
	else
		NET_MasterStaticFailed( ms );
}

static void NET_MasterStaticQuery( void )
{
	for( masterstatic_t *ms = ml.static_head; ms; ms = ms->next )
	{
		ms->cache_replayed = false;
		if( ms->in_flight || ms->fallback_pending || host.realtime < ms->next_query )
		{
			NET_MasterStaticCacheReplay( ms );
			continue;
		}

		NET_MasterStaticStart( ms, false );
	}
}

/*
=================
NET_MasterBeginRefresh

Called once when the user asks for the server list. GoldSrc (Steam) masters
ignore, for a while, clients that ask too often, and a client that is ignored
gets no servers at all. So the masters are not asked again before
cl_master_interval seconds passed, the caller shows the servers of the last
answer instead. A different filter is a different question and is not limited.

Returns true if the GoldSrc masters are going to be asked.
=================
*/
qboolean NET_MasterBeginRefresh( const char *filter )
{
	qboolean throttled = false;

	// Reload files on explicit refresh, not in the per-frame DNS retry loop.
	NET_LoadMastersVDF( NULL );
	NET_ClearSendState();
	NET_MasterStaticQuery();

	if( ml.gs_queried && cl_master_interval.value > 0.0f &&
		host.realtime - ml.gs_last_query < cl_master_interval.value &&
		!Q_strcmp( ml.filter, filter ))
		throttled = true;

	ml.gs_skip = throttled;

	if( throttled )
		return false;

	// new refresh: GoldSrc masters start again from the first batch
	ml.gs_queried = true;
	ml.gs_last_query = host.realtime;
	Q_strncpy( ml.filter, filter, sizeof( ml.filter ));

	for( master_t *master = ml.head; master; master = master->next )
	{
		master->pages = 0;
		master->paging = false;
		master->page_pending = false;
		master->replies = 0;
		master->received = 0;
		memset( &master->last_seed, 0, sizeof( master->last_seed ));
	}

	return true;
}

/*
=================
NET_MasterSecondsToRetry

How long until the GoldSrc masters may be asked again
=================
*/
int NET_MasterSecondsToRetry( void )
{
	double left = cl_master_interval.value - ( host.realtime - ml.gs_last_query );

	return left > 0.0 ? (int)ceil( left ) : 0;
}

/*
=================
NET_MasterQuery

=================
*/
qboolean NET_MasterQuery( uint32_t key, qboolean nat, const char *filter )
{
	char buf[512];
	size_t len = NET_BuildMasterServerScanRequest( buf, sizeof( buf ), key, nat, filter, PROTO_CURRENT, NULL );
	qboolean wait = NET_SendToMasters( NS_CLIENT, len, buf, PROTO_CURRENT );

	// goldsrc don't have nat traversal extensions
	if( !nat && !ml.gs_skip )
	{
		len = NET_BuildMasterServerScanRequest( buf, sizeof( buf ), 0, false, filter, PROTO_GOLDSRC, NULL );
		wait |= NET_SendToMasters( NS_CLIENT, len, buf, PROTO_GOLDSRC );
	}

	if( !wait )
		NET_ClearSendState();

	return wait;
}

static master_t *NET_GetMasterFromAdr( netadr_t adr );

/*
=================
NET_MasterReceived

Remember that a master answered, listmasters shows it
=================
*/
void NET_MasterReceived( netadr_t from, int count )
{
	master_t *master = NET_GetMasterFromAdr( from );

	if( !master )
		return;

	master->replies++;
	master->received += count;
	master->paging = false;
}

/*
=================
NET_MasterIsPaging

True while some GoldSrc master still owes us a batch, the client waits for
them before it queries the servers, see CL_MasterPoolFrame
=================
*/
qboolean NET_MasterIsPaging( void )
{
	for( master_t *master = ml.head; master; master = master->next )
	{
		if( master->paging && host.realtime < master->page_deadline )
			return true;
	}

	return false;
}

/*
=================
NET_MasterQueryNextPage

A GoldSrc master sends its list in batches of about 230 servers, the last
batch ends with 0.0.0.0:0. To get the next batch the client asks again,
using the last server it received as the starting point.

Returns true if the next batch was requested.
=================
*/
qboolean NET_MasterQueryNextPage( netadr_t from, netadr_t last )
{
	master_t *master = NET_GetMasterFromAdr( from );
	char buf[512];
	size_t len;

	if( !master || !master->gs || NET_NetadrType( &last ) != NA_IP )
		return false;

	// the master gave the same last server again, it ignores the starting point
	if( NET_CompareAdr( master->last_seed, last ))
		return false;

	if( master->pages >= (int)cl_master_pages.value - 1 ) // the first batch is page 1
		return false;

	// sent by NET_MasterFrame after a short pause
	master->pages++;
	master->last_seed = last;
	master->page_seed = last;
	master->page_pending = true;
	master->page_send_time = host.realtime + MASTER_PAGE_DELAY;
	master->paging = true;
	master->page_deadline = master->page_send_time + MASTER_PAGE_TIMEOUT;

	return true;
}

/*
=================
NET_MasterFrame

Sends the batch requests that were delayed by NET_MasterQueryNextPage
=================
*/

void NET_MasterFrame( void )
{
	// Schedule the HTTP fallback outside the HTTP completion callback.
	for( masterstatic_t *ms = ml.static_head; ms; ms = ms->next )
	{
		if( !ms->fallback_pending || ms->in_flight )
			continue;

		ms->fallback_pending = false;
		NET_MasterStaticStart( ms, true );
	}

	for( master_t *master = ml.head; master; master = master->next )
	{
		char buf[512];
		size_t len;

		if( !master->page_pending || host.realtime < master->page_send_time )
			continue;

		master->page_pending = false;

		len = NET_BuildMasterServerScanRequest( buf, sizeof( buf ), 0, false, ml.filter, PROTO_GOLDSRC, NET_AdrToString( master->page_seed ));
		if( !len )
		{
			master->paging = false;
			continue;
		}

		master->page_deadline = host.realtime + MASTER_PAGE_TIMEOUT;
		NET_SendPacket( NS_CLIENT, len, buf, master->adr );
	}
}

/*
========================
NET_MasterHeartbeat

========================
*/
void NET_MasterHeartbeat( void )
{
	if(( !public_server.value && !sv_nat.value ) || svs.maxclients == 1 )
		return; // only public servers send heartbeats

	if( Host_IsDedicated() && public_server.value )
	{
		static qboolean shown_serverlist_notice = false;

		if( !shown_serverlist_notice )
		{
			Con_Printf( "\n" );
			Con_Printf( "********************************************************************************\n" );
			Con_Printf( "*                                                                              *\n" );
			Con_Printf( "*  You set `public 1` on a dedicated server.                                   *\n" );
			Con_Printf( "*                                                                              *\n" );
			Con_Printf( "*  Legacy UDP master servers are deprecated. To make your server visible in    *\n" );
			Con_Printf( "*  the new HTTPS-based public server list, open a Pull Request to:             *\n" );
			Con_Printf( "*                                                                              *\n" );
			Con_Printf( "*      https://github.com/FWGS/server-list                                     *\n" );
			Con_Printf( "*                                                                              *\n" );
			Con_Printf( "********************************************************************************\n" );
			Con_Printf( "\n" );
			shown_serverlist_notice = true;
		}
	}

	for( master_t *m = ml.head; m; m = m->next )
	{
		if( host.realtime - m->last_heartbeat < HEARTBEAT_SECONDS )
			continue;

		if( m->gs )
			continue;

		switch( NET_GetMasterHostByName( m ))
		{
		case NET_EAI_AGAIN:
			m->last_heartbeat = MAX_HEARTBEAT; // retry on next frame
			if( sv_verbose_heartbeats.value )
				Con_Printf( S_NOTE "delay heartbeat to next frame until %s resolves\n", m->address );

			break;
		case NET_EAI_NONAME:
			m->last_heartbeat = host.realtime; // try to resolve again on next heartbeat
			break;
		case NET_EAI_OK:
			m->last_heartbeat = host.realtime;
			NET_AnnounceToMaster( m );
			break;
		}
	}
}

/*
=================
NET_MasterShutdown

Informs all masters that this server is going down
(ignored by master servers in current implementation)
=================
*/
void NET_MasterShutdown( void )
{
	NET_Config( true, false ); // allow remote
	while( NET_SendToMasters( NS_SERVER, 2, S2M_SHUTDOWN, PROTO_CURRENT ));
	NET_ClearSendState();
}


/*
========================
NET_GetMasterFromAdr

========================
*/
static master_t *NET_GetMasterFromAdr( netadr_t adr )
{
	for( master_t *master = ml.head; master; master = master->next )
	{
		if( NET_CompareAdr( adr, master->adr ))
			return master;
	}

	return NULL;
}


/*
========================
NET_GetMaster

========================
*/
qboolean NET_GetMaster( netadr_t from, uint *challenge, double *last_heartbeat )
{
	master_t *m = NET_GetMasterFromAdr( from );

	if( m )
	{
		*challenge = m->heartbeat_challenge;
		*last_heartbeat = m->last_heartbeat;
	}

	return m != NULL;
}

/*
========================
NET_IsMasterAdr

========================
*/
qboolean NET_IsMasterAdr( netadr_t adr, connprotocol_t *proto )
{
	master_t *master = NET_GetMasterFromAdr( adr );

	if( !master )
		return false;

	if( proto )
		*proto = master->gs ? PROTO_GOLDSRC : PROTO_CURRENT;

	return true;
}

/*
========================
NET_AddMaster

Add master to the list
========================
*/
// The retired public Valve UDP discovery hosts no longer resolve. Ignore
// their old VDF/xashcomm entries, not arbitrary GoldSrc/community masters.
static qboolean NET_IsRetiredMaster( const char *addr )
{
	static const char *const hosts[] =
	{
		"hl1master.steampowered.com",
		"hl2master.steampowered.com",
		"hl1master.discovery.steamserver.net",
		"hl2master.discovery.steamserver.net",
	};

	for( int i = 0; i < ARRAYSIZE( hosts ); i++ )
	{
		size_t len = Q_strlen( hosts[i] );
		if( Q_strnicmp( addr, hosts[i], len ))
			continue;

		const char *suffix = addr + len;
		if( *suffix == '.' )
			suffix++;
		if( *suffix == '\0' || *suffix == ':' )
			return true;
	}

	return false;
}

static master_t *NET_AddMaster( const char *addr )
{
	if( !addr[0] || NET_IsRetiredMaster( addr ))
		return NULL;

	for( master_t *master = ml.head; master; master = master->next )
	{
		if( !Q_stricmp( master->address, addr )) // already exists
			return master;
	}

	master_t *master = Mem_Calloc( host.mempool, sizeof( *master ));
	Q_strncpy( master->address, addr, sizeof( master->address ));

	if( ml.tail )
	{
		ml.tail->next = master;
		ml.tail = master;
	}
	else
	{
		ml.head = ml.tail = master;
	}

	return master;
}

static void NET_AddMaster_f( void )
{
	if( Cmd_Argc() != 2 && Cmd_Argc() != 3 )
	{
		Msg( S_USAGE "addmaster <address> [gs]\n");
		return;
	}

	master_t *master = NET_AddMaster( Cmd_Argv( 1 ));
	if( !master )
	{
		Con_Printf( "Invalid or retired UDP master: %s\n", Cmd_Argv( 1 ));
		return;
	}
	master->save = true;

	if( !Q_stricmp( Cmd_Argv( 2 ), "gs" ))
		master->gs = true;

	ml.modified = true; // save config
}

static masterstatic_t *NET_AddMasterStatic( const char *base )
{
	size_t base_len = Q_strlen( base );

	while( base_len > 0 && base[base_len - 1] == '/' )
		base_len--;

	if( base_len == 0 )
		return NULL;

	for( masterstatic_t *ms = ml.static_head; ms; ms = ms->next )
	{
		if( Q_strlen( ms->base ) == base_len && !Q_strnicmp( ms->base, base, base_len ))
			return ms;
	}

	masterstatic_t *ms = Mem_Calloc( host.mempool, sizeof( *ms ) + base_len + 1 );
	memcpy( ms->base, base, base_len );

	if( ml.static_tail )
	{
		ml.static_tail->next = ms;
		ml.static_tail = ms;
	}
	else
	{
		ml.static_head = ml.static_tail = ms;
	}

	return ms;
}

static void NET_AddMasterStatic_f( void )
{
	if( Cmd_Argc() != 2 )
	{
		Msg( S_USAGE "addmasterstatic <base-url>\n" );
		return;
	}

	masterstatic_t *ms = NET_AddMasterStatic( Cmd_Argv( 1 ));
	if( !ms )
		return;

	ms->save = true;
	ml.modified = true;
}

/*
========================
NET_ClearMasters

Clear master list
========================
*/
static void NET_ClearMasters_f( void )
{
	while( ml.head )
	{
		master_t *head = ml.head;
		ml.head = ml.head->next;
		Mem_Free( head );
	}

	ml.tail = NULL;

	while( ml.static_head )
	{
		masterstatic_t *head = ml.static_head;
		ml.static_head = ml.static_head->next;
		// HTTP callbacks still own in-flight entries.
		if( head->in_flight )
			head->removed = true;
		else
			Mem_Free( head );
	}

	ml.static_tail = NULL;
}

/*
========================
NET_ListMasters_f

Display current master linked list
========================
*/
static void NET_ListMasters_f( void )
{
	Con_Printf( "Master servers:\n" );

	int i = 1;
	for( master_t *master = ml.head; master; i++, master = master->next )
	{
		Con_Printf( "%d\t%s", i, master->address );
		if( master->adr.type != 0 )
			Con_Printf( "\t%s", NET_AdrToString( master->adr ));

		if( master->gs )
			Con_Printf( " GoldSrc" );

		if( master->v6only )
			Con_Printf( " IPv6-only");

		if( master->replies )
			Con_Printf( " [%u answer(s), %u server(s)]", master->replies, master->received );
		else if( master->adr.type != 0 )
			Con_Printf( " [no answer yet]" );
		else if( master->resolve_failures )
			Con_Printf( " [DNS unavailable, retry in %d s]", (int)ceil( Q_max( 0.0, master->resolve_time - host.realtime )));

		Con_Printf( "\n" );
	}

	if( ml.static_head )
		Con_Printf( "Static master base URLs:\n" );

	i = 1;
	for( masterstatic_t *ms = ml.static_head; ms; i++, ms = ms->next )
		Con_Printf( "%d\t%s%s\n", i, ms->base, ms->in_flight ? " (in flight)" : "" );
}

/*
========================
NET_LoadMasters

Load master server list from xashcomm.lst
========================
*/
static void NET_LoadMasters( void )
{
	char token[MAX_TOKEN];
	byte *afile = FS_LoadFile( "xashcomm.lst", NULL, false );

	if( !afile ) // file doesn't exist yet
	{
		Con_Reportf( "Cannot load xashcomm.lst\n" );
		return;
	}

	char *pfile = (char*)afile;

	// format: master <addr>\n
	while(( pfile = COM_ParseFile( pfile, token, sizeof( token ))))
	{
		master_t *master = NULL;

		//if( !Q_strcmp( token, "clear" ))
		//	NET_ClearMasters_f();

		if( !Q_strcmp( token, "master" )) // load addr
		{
			pfile = COM_ParseFile( pfile, token, sizeof( token ));
			if( !pfile || !token[0] ) break;
			master = NET_AddMaster( token );
		}
		else if( !Q_strcmp( token, "master6" ))
		{
			pfile = COM_ParseFile( pfile, token, sizeof( token ));
			if( !pfile || !token[0] ) break;
			master = NET_AddMaster( token );
			if( master )
				master->v6only = true;
		}
		else if( !Q_strcmp( token, "mastergs" ))
		{
			pfile = COM_ParseFile( pfile, token, sizeof( token ));
			if( !pfile || !token[0] ) break;
			master = NET_AddMaster( token );
			if( master )
				master->gs = true;
		}
		else if( !Q_strcmp( token, "masterstatic" ))
		{
			pfile = COM_ParseFile( pfile, token, sizeof( token ));
			if( pfile )
			{
				masterstatic_t *ms = NET_AddMasterStatic( token );
				if( ms )
					ms->save = true;
			}
		}

		if( master )
			master->save = true;
	}

	Mem_Free( afile );

	ml.modified = false;
}

#define VDF_MAX_DEPTH 8

// names tried for the file, in this order (the filesystem searches the game
// directories, so cstrike/MasterServers.vdf works). The last one is there because
// phone browsers tend to append .html when a file is downloaded
static const char *const master_vdf_names[] =
{
	"MasterServers.vdf",
	"platform/config/MasterServers.vdf",
	"config/MasterServers.vdf",
	"MasterServers.vdf.html",
};

/*
========================
NET_AddMasterGS

Add an address as GoldSrc master. MasterServers.vdf says it is a GoldSrc
(hl1) master, so if the same address is already in the list as a regular
Xash3D master (for example from xashcomm.lst), it is switched to GoldSrc,
otherwise it would be asked in the wrong protocol and never answer.
Returns true if the list changed.
========================
*/
static qboolean NET_AddMasterGS( const char *addr )
{
	if( !addr[0] || NET_IsRetiredMaster( addr ))
		return false;

	for( master_t *master = ml.head; master; master = master->next )
	{
		if( Q_stricmp( master->address, addr ))
			continue;

		if( master->gs )
			return false;

		master->gs = true;
		return true;
	}

	master_t *master = NET_AddMaster( addr );
	if( !master )
		return false;
	master->gs = true;
	return true;
}

/*
========================
NET_ParseMasterVDF

Parse MasterServers.vdf, the file used by GoldSrc clients (Steam and non-Steam):

"MasterServers"
{
	"hl1"
	{
		"0"
		{
			"addr"	"ms.varq.net:27010"
		}
	}
	"hl2"
	{
		...
	}
}

Every "addr" inside "hl1" (GoldSrc) is added as a GoldSrc master. "hl2" is for
the Source engine and is ignored. Returns how many masters were added.
========================
*/
static int NET_ParseMasterVDF( char *data )
{
	char key[MAX_TOKEN], value[MAX_TOKEN];
	char section[VDF_MAX_DEPTH][64];
	qboolean key_quoted, value_quoted;
	int depth = 0, count = 0;
	char *pfile = data;

	// skip UTF-8 BOM
	if( Q_strlen( pfile ) >= 3 && !memcmp( pfile, "\xEF\xBB\xBF", 3 ))
		pfile += 3;

	memset( section, 0, sizeof( section ));

	while(( pfile = COM_ParseFileSafe( pfile, key, sizeof( key ), 0, NULL, &key_quoted )) != NULL )
	{
		if( !key_quoted && !Q_strcmp( key, "}" ))
		{
			if( depth > 0 )
				depth--;
			continue;
		}

		pfile = COM_ParseFileSafe( pfile, value, sizeof( value ), 0, NULL, &value_quoted );
		if( !pfile )
			break;

		if( !value_quoted && !Q_strcmp( value, "}" ))
		{
			// key without a value
			if( depth > 0 )
				depth--;
			continue;
		}

		if( !value_quoted && !Q_strcmp( value, "{" ))
		{
			// "name" { opens a section; keep counting when too deep so braces stay balanced
			if( depth < VDF_MAX_DEPTH )
				Q_strncpy( section[depth], key, sizeof( section[0] ));
			depth++;
			continue;
		}

		// "key" "value", only "addr" inside "hl1" matters
		if( depth >= 2 && depth <= VDF_MAX_DEPTH && !Q_stricmp( key, "addr" ) && !Q_stricmp( section[0], "MasterServers" ) && !Q_stricmp( section[1], "hl1" ))
		{
			if( NET_AddMasterGS( value ))
				count++;
		}
	}

	return count;
}

/*
========================
NET_LoadMastersVDF

Load GoldSrc master servers from MasterServers.vdf. Without a name it tries
the usual places. Returns how many masters were added, -1 if no file was found
========================
*/
static int NET_LoadMastersVDF( const char *name )
{
	int total = 0;
	qboolean found = false;

	if( name && name[0] )
	{
		byte *data = FS_LoadFile( name, NULL, false );
		if( !data )
			return -1;

		total = NET_ParseMasterVDF(( char * )data );
		Mem_Free( data );
		Con_Reportf( "masterservers: %s added %d GoldSrc master(s)\n", name, total );
		return total;
	}

	// Merge all available paths: an empty/broken first file cannot mask another.
	for( int i = 0; i < ARRAYSIZE( master_vdf_names ); i++ )
	{
		byte *data = FS_LoadFile( master_vdf_names[i], NULL, false );
		if( !data )
			continue;

		found = true;
		int count = NET_ParseMasterVDF(( char * )data );
		Mem_Free( data );
		total += count;
		if( count )
			Con_Reportf( "masterservers: %s added %d GoldSrc master(s)\n", master_vdf_names[i], count );
	}

	return found ? total : -1;
}

static void NET_LoadMastersVDF_f( void )
{
	int count = NET_LoadMastersVDF( Cmd_Argv( 1 ));

	if( count < 0 )
	{
		Con_Printf( S_ERROR "MasterServers.vdf not found, put it in the game folder (cstrike) or use: loadmastervdf <file>\n" );
		return;
	}

	Con_Printf( "Added %d GoldSrc master(s) from MasterServers.vdf, use `listmasters` to see them\n", count );
}

/*
========================
NET_SaveMasters

Save master server list to xashcomm.lst, except for default
========================
*/
void NET_SaveMasters( void )
{
	if( !ml.modified )
		return;

	file_t *f = FS_Open( "xashcomm.lst", "w", true );

	if( !f )
	{
		Con_Reportf( S_ERROR "Couldn't write xashcomm.lst\n" );
		return;
	}

	for( master_t *m = ml.head; m; m = m->next )
	{
		const char *key;

		if( !m->save )
			continue;

		if( m->v6only )
			key = "master6";
		else if( m->gs )
			key = "mastergs";
		else
			key = "master";

		FS_Printf( f, "%s %s\n", key, m->address );
	}

	for( masterstatic_t *ms = ml.static_head; ms; ms = ms->next )
	{
		if( !ms->save )
			continue;

		FS_Printf( f, "masterstatic \"%s\"\n", ms->base );
	}

	FS_Close( f );
}

/*
========================
NET_InitMasters

Initialize master server list
========================
*/
void NET_InitMasters( void )
{
	Cmd_AddRestrictedCommand( "addmaster", NET_AddMaster_f, "add address to masterserver list" );
	Cmd_AddRestrictedCommand( "addmasterstatic", NET_AddMasterStatic_f, "add static HTTP masterserver base URL" );
	Cmd_AddRestrictedCommand( "clearmasters", NET_ClearMasters_f, "clear masterserver list" );
	Cmd_AddCommand( "listmasters", NET_ListMasters_f, "list masterservers" );
	Cmd_AddRestrictedCommand( "loadmastervdf", NET_LoadMastersVDF_f, "load GoldSrc masterservers from MasterServers.vdf" );

	Cvar_RegisterVariable( &sv_verbose_heartbeats );
	Cvar_RegisterVariable( &cl_master_pages );
	Cvar_RegisterVariable( &cl_master_interval );

#if 0
	NET_AddMasterStatic( "http://meltdown.lan/test" );
#endif
	// NOTE: do not use fwgs.github.io for GitHub pages
	// because org-wide URL is xash.su (for legacy reasons)
	NET_AddMasterStatic( MASTER_STATIC_DEFAULT );
	// The official gh-pages mirror is used only when the primary fails.
	// FIXME: cloudflare'd sources both HTTP and HTTPS

	// Respect the user's GoldSrc masters first, including VDF entries.
	NET_LoadMasters();
	NET_LoadMastersVDF( NULL );

	// If no usable GoldSrc master was configured, use a community directory.
	// This is not Valve's Steam service and does not require an API key.
	for( master_t *master = ml.head; master; master = master->next )
	{
		if( master->gs )
			return;
	}
	NET_AddMasterGS( MASTER_GOLDSRC_FALLBACK );
	Con_Reportf( "masterservers: using community GoldSrc master %s\n", MASTER_GOLDSRC_FALLBACK );
}
