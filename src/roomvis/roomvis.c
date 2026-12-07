/*
===========================================================================

RoomVis - compile-time room visibility for Wolfenstein: Enemy Territory

Implementation of the core runtime.  See roomvis.h for the model.

Nothing in this file talks to the engine: the only things it needs are the
four shared types, memcpy/memset/strlen/strcmp and a printf sink.  That is
what makes the host-side self test possible.

===========================================================================
*/

#include "roomvis.h"
#include <string.h>
#include <stdarg.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/* module state                                                       */
/* ------------------------------------------------------------------ */

rvStats_t rv;

/* active state of the registered temporary partitions (doors) */
static byte rvBlockClosed[RV_MAX_BLOCKS];

/* ------------------------------------------------------------------ */
/* small utilities                                                    */
/* ------------------------------------------------------------------ */

static int rvStrCaseCmp( const char *a, const char *b ) {
	int ca, cb;

	do {
		ca = ( unsigned char )*a++;
		cb = ( unsigned char )*b++;
		if ( ca >= 'A' && ca <= 'Z' ) {
			ca += 'a' - 'A';
		}
		if ( cb >= 'A' && cb <= 'Z' ) {
			cb += 'a' - 'A';
		}
		if ( ca != cb ) {
			return ca - cb;
		}
	} while ( ca );
	return 0;
}

static void rvStrCopy( char *dst, const char *src, int size ) {
	int i;

	if ( size <= 0 ) {
		return;
	}
	for ( i = 0; i + 1 < size && src[i]; i++ ) {
		dst[i] = src[i];
	}
	dst[i] = 0;
}

int RV_PopCount( unsigned int v ) {
	unsigned int n;

	n = v - ( ( v >> 1 ) & 0x55555555u );
	n = ( n & 0x33333333u ) + ( ( n >> 2 ) & 0x33333333u );
	n = ( n + ( n >> 4 ) ) & 0x0f0f0f0fu;
	return ( int )( ( n * 0x01010101u ) >> 24 );
}

rvBool RV_BitIndexSet( const unsigned int *mask, int b ) {
	if ( b < 0 || b >= RV_MAX_ROOMS ) {
		return qfalse;
	}
	return RV_BIT_TEST( mask, b ) ? qtrue : qfalse;
}

int RV_CountRooms( const unsigned int *mask ) {
	int i, n;

	n = 0;
	for ( i = 0; i < RV_ROOM_WORDS; i++ ) {
		n += RV_PopCount( mask[i] );
	}
	return n;
}

int RV_FirstRoom( const unsigned int *mask ) {
	int i;

	for ( i = 0; i < RV_MAX_ROOMS; i++ ) {
		if ( RV_BIT_TEST( mask, i ) ) {
			return i;
		}
	}
	return -1;
}

int RV_NextRoom( const unsigned int *mask, int after ) {
	int i;

	for ( i = after + 1; i < RV_MAX_ROOMS; i++ ) {
		if ( RV_BIT_TEST( mask, i ) ) {
			return i;
		}
	}
	return -1;
}

int RV_CRC32( unsigned int crc, const void *data, int len ) {
	const unsigned char *p;
	int i, k;

	p = ( const unsigned char * )data;
	crc = ~crc;
	for ( i = 0; i < len; i++ ) {
		crc ^= p[i];
		for ( k = 0; k < 8; k++ ) {
			if ( crc & 1u ) {
				crc = ( crc >> 1 ) ^ 0xedb88320u;
			} else {
				crc >>= 1;
			}
		}
	}
	return ( int )~crc;
}

/* ------------------------------------------------------------------ */
/* rooms: parse the authoring text                                    */
/* ------------------------------------------------------------------ */

#define RV_MAX_LINE 512
#define RV_MAX_TOKENS 24

static int rvTokenize( char *line, char **tokens, int maxTokens ) {
	int n;
	char *p;

	n = 0;
	p = line;
	while ( *p ) {
		while ( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ) {
			p++;
		}
		if ( !*p || *p == '#' || *p == '/' ) {
			break;
		}
		if ( n == maxTokens ) {
			break;
		}
		tokens[n++] = p;
		while ( *p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' ) {
			p++;
		}
		if ( *p ) {
			*p++ = 0;
		}
	}
	return n;
}

static int rvParseFloats( char **tok, int num, float *out ) {
	int i;

	for ( i = 0; i < num; i++ ) {
		if ( !tok[i] ) {
			return 0;
		}
		out[i] = ( float )atof( tok[i] );
	}
	return 1;
}

static int rvFindRoomName( const char *name ) {
	int i;

	for ( i = 0; i < rv.numRooms; i++ ) {
		if ( !rvStrCaseCmp( rv.rooms[i].name, name ) ) {
			return i;
		}
	}
	return -1;
}

static void rvSetError( const char *fmt, ... ) {
	va_list ap;

	va_start( ap, fmt );
	vsprintf( rv.error, fmt, ap );
	va_end( ap );
	rv.error[sizeof( rv.error ) - 1] = 0;
}

static int rvAddBox( const char *name, const float *mins, const float *maxs, int flags ) {
	int i, l;

	l = rvFindRoomName( name );
	if ( l < 0 ) {
		if ( rv.numRooms >= RV_MAX_ROOMS ) {
			rvSetError( "too many rooms (max %d)", RV_MAX_ROOMS );
			return 0;
		}
		l = rv.numRooms++;
		memset( &rv.rooms[l], 0, sizeof( rv.rooms[l] ) );
		rvStrCopy( rv.rooms[l].name, name, sizeof( rv.rooms[l].name ) );
		for ( i = 0; i < 3; i++ ) {
			rv.rooms[l].mins[i] = mins[i];
			rv.rooms[l].maxs[i] = maxs[i];
		}
		rv.rooms[l].flags = flags;
		return 1;
	}

	/* same room authored as several boxes: grow the AABB that indexes it.
	   Exact per-box tests are still used for points and entity boxes. */
	for ( i = 0; i < 3; i++ ) {
		if ( mins[i] < rv.rooms[l].mins[i] ) {
			rv.rooms[l].mins[i] = mins[i];
		}
		if ( maxs[i] > rv.rooms[l].maxs[i] ) {
			rv.rooms[l].maxs[i] = maxs[i];
		}
	}
	rv.rooms[l].flags |= flags;
	return 1;
}

int RV_LoadRooms( const char *text, int len ) {
	char line[RV_MAX_LINE];
	int pos, count;
	int err;

	RV_Free();

	if ( !text || len <= 0 ) {
		rv.isFull = 1;
		RV_BuildFullMatrix();
		return 1;
	}

	pos = 0;
	err = 0;
	while ( pos < len && !err ) {
		int n, used;
		char *tok[RV_MAX_TOKENS];

		used = 0;
		while ( pos < len && used < RV_MAX_LINE - 1 ) {
			if ( text[pos] == '\n' ) {
				pos++;
				break;
			}
			line[used++] = text[pos++];
		}
		line[used] = 0;

		n = rvTokenize( line, tok, RV_MAX_TOKENS );
		if ( n == 0 ) {
			continue;
		}

		if ( !rvStrCaseCmp( tok[0], "room" ) ) {
			float mins[3], maxs[3];
			int flags;

			if ( n < 8 ) {
				rvSetError( "room needs <name> <minx> <miny> <minz> <maxx> <maxy> <maxz>: %s", line );
				err = 1;
				break;
			}
			if ( !rvParseFloats( &tok[2], 6, mins ) ) {
				rvSetError( "bad room bounds: %s", line );
				err = 1;
				break;
			}
			maxs[0] = mins[3];
			maxs[1] = mins[4];
			maxs[2] = mins[5];
			flags = ( n > 8 ) ? atoi( tok[8] ) : 0;
			if ( mins[0] > maxs[0] || mins[1] > maxs[1] || mins[2] > maxs[2] ) {
				rvSetError( "room has inverted bounds: %s", tok[1] );
				err = 1;
				break;
			}
			if ( !rvAddBox( tok[1], mins, maxs, flags ) ) {
				err = 1;
			}
		} else if ( !rvStrCaseCmp( tok[0], "door" ) ) {
			unsigned int mask[RV_ROOM_WORDS];
			int i;

			if ( n < 3 ) {
				rvSetError( "door needs <name> <room> [room...]" );
				err = 1;
				break;
			}
			RV_MASK_ZERO( mask );
			for ( i = 2; i < n; i++ ) {
				int r;

				r = rvFindRoomName( tok[i] );
				if ( r < 0 ) {
					rvSetError( "door %s references unknown room %s", tok[1], tok[i] );
					err = 1;
					break;
				}
				RV_BIT_SET( mask, r );
			}
			if ( !err && !RV_AddBlock( tok[1], mask ) ) {
				rvSetError( "too many doors (max %d)", RV_MAX_BLOCKS );
				err = 1;
			}
		}
	}

	if ( err ) {
		RV_Free();
		rv.isFull = 1;
		RV_BuildFullMatrix();
		return 0;
	}

	rv.isFull = 0;
	rv.matrixLoaded = 0;
	RV_BuildIdentityMatrix();

	if ( rv.numRooms == 0 ) {
		rv.isFull = 1;
		RV_BuildFullMatrix();
	}
	return 1;
}

void RV_Free( void ) {
	if ( rv.leafRoom ) {
		free( rv.leafRoom );
		rv.leafRoom = 0;
	}
	if ( rv.view ) {
		free( rv.view );
		rv.view = 0;
	}
	memset( rv.rooms, 0, sizeof( rv.rooms ) );
	memset( rv.blockMask, 0, sizeof( rv.blockMask ) );
	memset( rv.blockName, 0, sizeof( rv.blockName ) );
	memset( rvBlockClosed, 0, sizeof( rvBlockClosed ) );
	rv.numRooms = 0;
	rv.numLeaves = 0;
	rv.matrixLoaded = 0;
	rv.isFull = 1;
	rv.numBlocks = 0;
	rv.error[0] = 0;
	RV_MASK_ZERO( rv.fullRow );
}

int RV_NumRooms( void ) {
	return rv.numRooms;
}

const rvRoom_t *RV_Room( int index ) {
	if ( index < 0 || index >= rv.numRooms ) {
		return 0;
	}
	return &rv.rooms[index];
}

int RV_FindRoom( const char *name ) {
	if ( !name ) {
		return -1;
	}
	return rvFindRoomName( name );
}

/* ------------------------------------------------------------------ */
/* matrix                                                             */
/* ------------------------------------------------------------------ */

static void rvAllocRows( void ) {
	if ( !rv.view && rv.numRooms > 0 ) {
		rv.view = ( unsigned int * )malloc( RV_MAX_ROOMS * RV_ROOM_WORDS * sizeof( unsigned int ) );
	}
	if ( rv.view ) {
		memset( rv.view, 0, RV_MAX_ROOMS * RV_ROOM_WORDS * sizeof( unsigned int ) );
	}
}

void RV_BuildFullMatrix( void ) {
	int i, w;

	rvAllocRows();
	if ( !rv.view ) {
		return;
	}
	RV_MASK_FILL( rv.fullRow );
	for ( i = 0; i < rv.numRooms; i++ ) {
		for ( w = 0; w < RV_ROOM_WORDS; w++ ) {
			rv.view[i * RV_ROOM_WORDS + w] = 0xffffffffu;
		}
	}
	rv.matrixLoaded = 0;
}

void RV_BuildIdentityMatrix( void ) {
	int i, w;

	rvAllocRows();
	if ( !rv.view ) {
		return;
	}
	RV_MASK_ZERO( rv.fullRow );
	for ( i = 0; i < rv.numRooms; i++ ) {
		for ( w = 0; w < RV_ROOM_WORDS; w++ ) {
			rv.view[i * RV_ROOM_WORDS + w] = 0;
		}
		RV_BIT_SET( &rv.view[i * RV_ROOM_WORDS], i );
	}
	rv.matrixLoaded = 0;
}

const unsigned int *RV_ViewRow( int room ) {
	if ( room < 0 || room >= rv.numRooms || !rv.view ) {
		return rv.fullRow;
	}
	return &rv.view[room * RV_ROOM_WORDS];
}

int RV_VerifyDefCrc( const char *roomsText, int len ) {
	unsigned int crc;

	if ( !roomsText || len <= 0 ) {
		return 1;
	}
	crc = ( unsigned int )RV_CRC32( 0, roomsText, len );
	if ( crc == rv.defCrc ) {
		return 1;
	}
	rvSetError( ".rvr was built from different .rooms (0x%08x vs 0x%08x)",
				rv.defCrc, crc );
	RV_BuildFullMatrix();
	return 0;
}

const unsigned int *RV_FullRow( void ) {
	return rv.fullRow;
}

/* .rvr layout, little endian:
	u32 magic, u32 version, u32 numRooms, u32 rowBytes,
	u32 flags, u32 defCrc, u32 rows[numRooms][rowBytes/4]
   rowBytes must be RV_ROOM_BYTES so a truncated or future file can never
   make the reader walk out of its own row storage.
   After a successful load rv.defCrc holds the CRC of the .rooms text the
   matrix was built from; the host compares it with RV_CRC32( 0, text, len )
   and falls back to RV_BuildFullMatrix() on a mismatch. */
int RV_LoadMatrix( const char *buf, int len ) {
	const unsigned char *p;
	unsigned int magic, version, rooms, rowBytes, flags;
	int i, j, asym;
	if ( !buf || len < 24 ) {
		return 0;
	}
	p = ( const unsigned char * )buf;
	memcpy( &magic, p + 0, 4 );
	memcpy( &version, p + 4, 4 );
	memcpy( &rooms, p + 8, 4 );
	memcpy( &rowBytes, p + 12, 4 );
	memcpy( &flags, p + 16, 4 );
	memcpy( &rv.defCrc, p + 20, 4 );

	if ( magic != RV_MATRIX_MAGIC || version != RV_LOAD_VERSION ) {
		rvSetError( "bad .rvr magic/version" );
		return 0;
	}
	if ( flags & ~0x3u ) {
		rvSetError( ".rvr flags 0x%x not understood", flags );
		return 0;
	}
	if ( rooms > RV_MAX_ROOMS || rowBytes != RV_ROOM_BYTES ) {
		rvSetError( "bad .rvr dimensions (%u rooms, %u bytes/row)", rooms, rowBytes );
		return 0;
	}
	if ( len < 24 + ( int )rooms * RV_ROOM_BYTES ) {
		rvSetError( "truncated .rvr" );
		return 0;
	}
	if ( ( int )rooms != rv.numRooms ) {
		/* definitions changed since the compile: keep the boxes, but do not
		   trust the matrix.  A full matrix is the safe fallback. */
		rvSetError( ".rvr has %u rooms, .rooms has %d - regenerate", rooms, rv.numRooms );
		RV_BuildFullMatrix();
		return 0;
	}

	rvAllocRows();
	if ( !rv.view ) {
		return 0;
	}
	{
		int n = rooms * RV_ROOM_WORDS;
		const unsigned int *src = ( const unsigned int * )( p + 24 );
		for ( i = 0; i < n; i++ ) {
			memcpy( &rv.view[i], &src[i], 4 );
		}
	}

	/* invariants: every room sees itself; report asymmetry */
	asym = 0;
	for ( i = 0; i < ( int )rooms; i++ ) {
		if ( !RV_BIT_TEST( &rv.view[i * RV_ROOM_WORDS], i ) ) {
			RV_BIT_SET( &rv.view[i * RV_ROOM_WORDS], i );
			asym++;
		}
		for ( j = 0; j < ( int )rooms; j++ ) {
			if ( RV_BIT_TEST( &rv.view[i * RV_ROOM_WORDS], j ) &&
				 !RV_BIT_TEST( &rv.view[j * RV_ROOM_WORDS], i ) ) {
				asym++;
			}
		}
	}

	rv.matrixLoaded = 1;
	rv.isFull = 0;
	RV_MASK_ZERO( rv.fullRow );
	if ( asym ) {
		rvSetError( ".rvr matrix not reflexive/symmetric (%d)", asym );
	}
	return 1;
}

int RV_SaveMatrix( unsigned char *buf, int maxLen ) {
	unsigned int hdr[6];
	int i, n;

	n = 24 + rv.numRooms * RV_ROOM_BYTES;
	if ( !buf || maxLen < n ) {
		return -1;
	}
	hdr[0] = RV_MATRIX_MAGIC;
	hdr[1] = RV_LOAD_VERSION;
	hdr[2] = ( unsigned int )rv.numRooms;
	hdr[3] = RV_ROOM_BYTES;
	hdr[4] = 0;
	hdr[5] = 0;
	memcpy( buf, hdr, sizeof( hdr ) );
	for ( i = 0; i < rv.numRooms; i++ ) {
		memcpy( buf + 24 + i * RV_ROOM_BYTES, &rv.view[i * RV_ROOM_WORDS], RV_ROOM_BYTES );
	}
	return n;
}

/* ------------------------------------------------------------------ */
/* room geometry                                                      */
/* ------------------------------------------------------------------ */

static rvBool rvPointInBox( const float *p, const float *mins, const float *maxs ) {
	return ( p[0] >= mins[0] && p[0] <= maxs[0] &&
			 p[1] >= mins[1] && p[1] <= maxs[1] &&
			 p[2] >= mins[2] && p[2] <= maxs[2] ) ? qtrue : qfalse;
}

int RV_PointRoomEx( const float p[3] ) {
	int i, best, bestVolume;

	best = -1;
	bestVolume = 0x7fffffff;
	for ( i = 0; i < rv.numRooms; i++ ) {
		const rvRoom_t *r = &rv.rooms[i];
		float vol;

		if ( !rvPointInBox( p, r->mins, r->maxs ) ) {
			continue;
		}
		/* smallest containing box wins: a cabinet authored inside a bigger
		   room does not get swallowed by it. */
		vol = ( r->maxs[0] - r->mins[0] ) * ( r->maxs[1] - r->mins[1] ) * ( r->maxs[2] - r->mins[2] );
		if ( ( int )vol < bestVolume ) {
			bestVolume = ( int )vol;
			best = i;
		}
	}
	return ( best >= 0 ) ? best : RV_ROOM_NONE;
}

int RV_PointRoom( const rvVec3 p ) {
	return RV_PointRoomEx( p );
}

static rvBool rvBoxOverlaps( const float *mins, const float *maxs, const rvRoom_t *r ) {
	if ( maxs[0] < r->mins[0] || mins[0] > r->maxs[0] ) {
		return qfalse;
	}
	if ( maxs[1] < r->mins[1] || mins[1] > r->maxs[1] ) {
		return qfalse;
	}
	if ( maxs[2] < r->mins[2] || mins[2] > r->maxs[2] ) {
		return qfalse;
	}
	return qtrue;
}

static int rvBoxRooms( const float mins[3], const float maxs[3], unsigned int *out ) {
	int i, count;

	if ( !out ) {
		return 0;
	}
	RV_MASK_ZERO( out );
	count = 0;
	for ( i = 0; i < rv.numRooms; i++ ) {
		if ( !rvBoxOverlaps( mins, maxs, &rv.rooms[i] ) ) {
			continue;
		}
		if ( count >= RV_MAX_ENT_ROOMS ) {
			break;
		}
		RV_BIT_SET( out, i );
		count++;
	}
	return count;
}

int RV_BoxRoomsEx( const float mins[3], const float maxs[3], unsigned int *out ) {
	return rvBoxRooms( mins, maxs, out );
}

int RV_BoxRooms( const float mins[3], const float maxs[3], unsigned int *out ) {
	return rvBoxRooms( mins, maxs, out );
}

void RV_AddRoomBit( unsigned int *mask, int room ) {
	if ( mask && room >= 0 && room < rv.numRooms ) {
		RV_BIT_SET( mask, room );
	}
}

void RV_AddRoomBitByName( unsigned int *mask, const char *name ) {
	int r;

	r = RV_FindRoom( name );
	if ( r >= 0 ) {
		RV_AddRoomBit( mask, r );
	}
}

/* ------------------------------------------------------------------ */
/* leaf -> room                                                       */
/* ------------------------------------------------------------------ */

void RV_SetLeafCount( int numLeaves ) {
	if ( rv.leafRoom ) {
		free( rv.leafRoom );
		rv.leafRoom = 0;
	}
	rv.numLeaves = 0;
	if ( numLeaves <= 0 ) {
		return;
	}
	rv.leafRoom = ( byte * )malloc( numLeaves );
	if ( !rv.leafRoom ) {
		return;
	}
	memset( rv.leafRoom, RV_ROOM_NONE, numLeaves );
	rv.numLeaves = numLeaves;
}

void RV_SetLeafRoom( int leaf, int room ) {
	if ( !rv.leafRoom || leaf < 0 || leaf >= rv.numLeaves ) {
		return;
	}
	rv.leafRoom[leaf] = ( byte )( ( room < 0 || room >= rv.numRooms ) ? RV_ROOM_NONE : room );
}

int RV_LeafRoom( int leaf ) {
	if ( !rv.leafRoom || leaf < 0 || leaf >= rv.numLeaves ) {
		return RV_ROOM_NONE;
	}
	return rv.leafRoom[leaf];
}

/* ------------------------------------------------------------------ */
/* doors / partitions                                                 */
/* ------------------------------------------------------------------ */

int RV_AddBlock( const char *name, const unsigned int *rooms ) {
	int i;

	if ( !rooms || RV_MASK_ISZERO( rooms ) ) {
		return -1;
	}
	for ( i = 0; i < rv.numBlocks; i++ ) {
		if ( name && !rvStrCaseCmp( rv.blockName[i], name ) ) {
			RV_MASK_COPY( rv.blockMask[i], rooms );
			return i;
		}
	}
	if ( rv.numBlocks >= RV_MAX_BLOCKS ) {
		return -1;
	}
	i = rv.numBlocks++;
	RV_MASK_COPY( rv.blockMask[i], rooms );
	if ( name ) {
		rvStrCopy( rv.blockName[i], name, sizeof( rv.blockName[i] ) );
	} else {
		rv.blockName[i][0] = 0;
	}
	rvBlockClosed[i] = 0;
	return i;
}

rvBool RV_SetBlockClosedByIndex( int index, rvBool closed ) {
	if ( index < 0 || index >= rv.numBlocks ) {
		return qfalse;
	}
	rvBlockClosed[index] = closed ? 1 : 0;
	return qtrue;
}

rvBool RV_SetBlockClosed( const char *name, rvBool closed ) {
	int i;

	if ( !name ) {
		return qfalse;
	}
	for ( i = 0; i < rv.numBlocks; i++ ) {
		if ( !rvStrCaseCmp( rv.blockName[i], name ) ) {
			rvBlockClosed[i] = closed ? 1 : 0;
			return qtrue;
		}
	}
	return qfalse;
}

void RV_CloseAllBlocks( void ) {
	int i;

	for ( i = 0; i < rv.numBlocks; i++ ) {
		rvBlockClosed[i] = 1;
	}
}

int RV_NumBlocks( void ) {
	return rv.numBlocks;
}

const char *RV_BlockName( int index ) {
	if ( index < 0 || index >= rv.numBlocks ) {
		return "";
	}
	return rv.blockName[index];
}

/* ------------------------------------------------------------------ */
/* the runtime query                                                  */
/* ------------------------------------------------------------------ */

void RV_View( int room, unsigned int *out ) {
	int i;

	if ( !out ) {
		return;
	}
	if ( room < 0 || room >= rv.numRooms || !rv.view ) {
		RV_MASK_COPY( out, rv.fullRow );
	} else {
		RV_MASK_COPY( out, &rv.view[room * RV_ROOM_WORDS] );
	}
	for ( i = 0; i < rv.numBlocks; i++ ) {
		if ( rvBlockClosed[i] ) {
			RV_MASK_ANDNOT( out, rv.blockMask[i] );
		}
	}
	/* a closed door must never hide the room the viewer stands in */
	if ( room >= 0 && room < rv.numRooms ) {
		RV_BIT_SET( out, room );
	}
}

int RV_ViewTo( int room, unsigned int *out ) {
	RV_View( room, out );
	return RV_CountRooms( out );
}

rvBool RV_EntityVisible( const unsigned int *viewRow, const unsigned int *entRooms ) {
	if ( !viewRow || !entRooms ) {
		return qfalse;
	}
	return RV_MASK_OVERLAPS( viewRow, entRooms ) ? qtrue : qfalse;
}

/* ------------------------------------------------------------------ */
/* team rules                                                         */
/* ------------------------------------------------------------------ */

unsigned int RV_TeamMask( int team ) {
	return RV_TEAM_BIT( team );
}

void RV_RuleTeam( unsigned int *rule, int team ) {
	if ( rule ) {
		*rule |= RV_TEAM_BIT( team );
	}
}

/* ------------------------------------------------------------------ */
/* diagnostics                                                        */
/* ------------------------------------------------------------------ */

static void rvNullPrint( const char *fmt, ... ) {
	(void)fmt;
}

void RV_Print( void ( *print )( const char *fmt, ... ) ) {
	int i, j, edges;

	if ( !print ) {
		print = rvNullPrint;
	}
	print( "RoomVis: %d rooms, %d leaves, %d blocks, matrix=%s%s\n",
		   rv.numRooms, rv.numLeaves, rv.numBlocks,
		   rv.matrixLoaded ? "loaded" : "fallback",
		   rv.isFull ? " (full)" : "" );
	if ( rv.error[0] ) {
		print( "RoomVis: warning: %s\n", rv.error );
	}
	edges = 0;
	for ( i = 0; i < rv.numRooms; i++ ) {
		for ( j = i + 1; j < rv.numRooms; j++ ) {
			if ( rv.view && RV_BIT_TEST( &rv.view[i * RV_ROOM_WORDS], j ) ) {
				edges++;
			}
		}
	}
	if ( rv.numRooms > 0 ) {
		print( "RoomVis: %d visible room pairs (avg %.1f rooms/row)\n",
			   edges, rv.numRooms ? ( 2.0 * edges / rv.numRooms + 1.0 ) : 0.0 );
	}
	for ( i = 0; i < rv.numBlocks; i++ ) {
		print( "RoomVis: door[%d] '%s' rooms=%d %s\n", i, rv.blockName[i],
			   RV_CountRooms( rv.blockMask[i] ), rvBlockClosed[i] ? "closed" : "open" );
	}
}

void RV_DumpAscii( void ( *print )( const char *fmt, ... ), int maxRooms ) {
	int i, j;

	if ( !print ) {
		print = rvNullPrint;
	}
	if ( maxRooms <= 0 || maxRooms > rv.numRooms ) {
		maxRooms = rv.numRooms;
	}
	for ( i = 0; i < maxRooms; i++ ) {
		char line[RV_MAX_ROOMS + 1];
		int len;

		len = 0;
		line[len++] = ' ';
		for ( j = 0; j < maxRooms; j++ ) {
			line[len++] = ( rv.view && RV_BIT_TEST( &rv.view[i * RV_ROOM_WORDS], j ) ) ? '#' : '.';
		}
		line[len] = 0;
		print( "%-20s %s\n", rv.rooms[i].name, line );
	}
}
