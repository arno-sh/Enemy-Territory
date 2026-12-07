/*
===========================================================================

RoomVis - compile-time room visibility for Wolfenstein: Enemy Territory

This file is part of a room-visibility extension to the Wolf ET GPL source
code.  It is distributed under the same terms as the rest of the source
tree (GNU GPL v3, see COPYING.txt).

The idea, in one paragraph:

  The map is a building.  Every room carries a *compile-time* list of the
  rooms it can see (a row of bits).  Every entity carries the list of rooms
  it occupies (at most RV_MAX_ENT_ROOMS bits).  A player standing in room R
  receives an entity E iff  view[R] & rooms[E] != 0.  Doors are extra
  temporary partitions folded into view[R] at runtime; team-only entities
  (mines) are an extra per-entity rule checked next to the room test.

  No per-frame leaf walking, no cluster arrays: one 256-bit AND per entity.

This header is engine independent on purpose: it only needs the four engine
types below (qboolean, vec3_t, byte, qfalse/qtrue) and can be compiled
standalone for the host-side test harness.

===========================================================================
*/

#ifndef __ROOMVIS_H
#define __ROOMVIS_H

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* engine types (from game/q_shared.h).  The fallbacks only exist so the
   host-side test harness can build this module without the engine.     */
/* ------------------------------------------------------------------ */
#if defined( Q_SHARED_H ) || defined( __Q_SHARED_H ) || defined( ROOMVIS_USE_ENGINE_TYPES )
typedef qboolean rvBool;
typedef vec3_t rvVec3;
#else
typedef int rvBool;
typedef float rvVec3[3];
#define qfalse  0
#define qtrue   1
#endif

#ifndef byte
typedef unsigned char byte;
#endif

/* ------------------------------------------------------------------ */
/* limits and constants                                               */
/* ------------------------------------------------------------------ */

/* One viewer row is at most 256 rooms => 8 uint32 words.  The file format
   always stores RV_MAX_ROOMS bits so a broken/old file can never be read
   out of bounds.  Bump RV_MAX_ROOMS and the format version together. */
#define RV_MAX_ROOMS        256
#define RV_MAX_ENT_ROOMS    16      /* per-entity room bits: 16 rooms max */
#define RV_MAX_VIEW_ROOMS   256
#define RV_ROOM_BYTES       32      /* RV_MAX_ROOMS / 8 */
#define RV_ROOM_WORDS       8       /* RV_MAX_ROOMS / 32 */
#define RV_ROW_WORDS        RV_ROOM_WORDS
#define RV_ROW_BYTES        RV_ROOM_BYTES
#define RV_MAX_BLOCKS       32      /* doors / extra partitions per map     */
#define RV_MAX_TEAMS        16      /* rvTeamMask bits                      */

#define RV_ROOM_NONE        0xff    /* leaf is not inside any room          */

#define RV_DEFAULT_GRID     128.0f  /* offline sampler step (map units)     */
#define RV_DEFAULT_MAXSAMP  64      /* points kept per room                 */
#define RV_LOAD_VERSION     2u      /* .rvr header version (tool and loader) */
#define RV_MATRIX_MAGIC     0x31565243u     /* "CRV1" (little endian)      */

#define RV_TEAM_BIT( t )    ( 1u << ( ( t ) & 31 ) )

/* ------------------------------------------------------------------ */
/* bit helpers                                                        */
/* ------------------------------------------------------------------ */
#define RV_BIT_SET( row, b )    ( ( row )[( b ) >> 5] |=  ( 1u << ( ( b ) & 31 ) ) )
#define RV_BIT_CLEAR( row, b )  ( ( row )[( b ) >> 5] &= ~( 1u << ( ( b ) & 31 ) ) )
#define RV_BIT_TEST( row, b )   ( ( ( row )[( b ) >> 5] >> ( ( b ) & 31 ) ) & 1u )

/* 256-bit masks.  rows are RV_ROOM_WORDS long. */
#define RV_MASK_ZERO( d )       do { ( d )[0] = ( d )[1] = ( d )[2] = ( d )[3] = \
									 ( d )[4] = ( d )[5] = ( d )[6] = ( d )[7] = 0; } while ( 0 )
#define RV_MASK_FILL( d )       do { ( d )[0] = ( d )[1] = ( d )[2] = ( d )[3] = \
									 ( d )[4] = ( d )[5] = ( d )[6] = ( d )[7] = 0xffffffffu; } while ( 0 )
#define RV_MASK_COPY( d, s )    do { ( d )[0] = ( s )[0]; ( d )[1] = ( s )[1]; \
									 ( d )[2] = ( s )[2]; ( d )[3] = ( s )[3]; \
									 ( d )[4] = ( s )[4]; ( d )[5] = ( s )[5]; \
									 ( d )[6] = ( s )[6]; ( d )[7] = ( s )[7]; } while ( 0 )
#define RV_MASK_OR( d, s )      do { ( d )[0] |= ( s )[0]; ( d )[1] |= ( s )[1]; \
									 ( d )[2] |= ( s )[2]; ( d )[3] |= ( s )[3]; \
									 ( d )[4] |= ( s )[4]; ( d )[5] |= ( s )[5]; \
									 ( d )[6] |= ( s )[6]; ( d )[7] |= ( s )[7]; } while ( 0 )
#define RV_MASK_AND( d, s )     do { ( d )[0] &= ( s )[0]; ( d )[1] &= ( s )[1]; \
									 ( d )[2] &= ( s )[2]; ( d )[3] &= ( s )[3]; \
									 ( d )[4] &= ( s )[4]; ( d )[5] &= ( s )[5]; \
									 ( d )[6] &= ( s )[6]; ( d )[7] &= ( s )[7]; } while ( 0 )
#define RV_MASK_ANDNOT( d, s )  do { ( d )[0] &= ~( s )[0]; ( d )[1] &= ~( s )[1]; \
									 ( d )[2] &= ~( s )[2]; ( d )[3] &= ~( s )[3]; \
									 ( d )[4] &= ~( s )[4]; ( d )[5] &= ~( s )[5]; \
									 ( d )[6] &= ~( s )[6]; ( d )[7] &= ~( s )[7]; } while ( 0 )

/* true if any bit of ( a & b ) is set */
#define RV_MASK_OVERLAPS( a, b ) ( ( ( ( a )[0] & ( b )[0] ) | ( ( a )[1] & ( b )[1] ) | \
									 ( ( a )[2] & ( b )[2] ) | ( ( a )[3] & ( b )[3] ) | \
									 ( ( a )[4] & ( b )[4] ) | ( ( a )[5] & ( b )[5] ) | \
									 ( ( a )[6] & ( b )[6] ) | ( ( a )[7] & ( b )[7] ) ) != 0 )

/* true if every bit of ( a & b ) is set */
#define RV_MASK_CONTAINS( a, b ) ( ( ( ( a )[0] & ( b )[0] ) == ( b )[0] ) && \
								   ( ( ( a )[1] & ( b )[1] ) == ( b )[1] ) && \
								   ( ( ( a )[2] & ( b )[2] ) == ( b )[2] ) && \
								   ( ( ( a )[3] & ( b )[3] ) == ( b )[3] ) && \
								   ( ( ( a )[4] & ( b )[4] ) == ( b )[4] ) && \
								   ( ( ( a )[5] & ( b )[5] ) == ( b )[5] ) && \
								   ( ( ( a )[6] & ( b )[6] ) == ( b )[6] ) && \
								   ( ( ( a )[7] & ( b )[7] ) == ( b )[7] ) )

/* true if no bit of ( a & b ) is set */
#define RV_MASK_DISJOINT( a, b ) ( !RV_MASK_OVERLAPS( a, b ) )

#define RV_MASK_ISZERO( a )     ( ( ( ( a )[0] | ( a )[1] ) | ( ( a )[2] | ( a )[3] ) | \
								   ( ( a )[4] | ( a )[5] ) | ( ( a )[6] | ( a )[7] ) ) == 0 )
#define RV_MASK_ISEQUAL( a, b ) ( ( ( a )[0] == ( b )[0] ) && ( ( a )[1] == ( b )[1] ) && \
								  ( ( a )[2] == ( b )[2] ) && ( ( a )[3] == ( b )[3] ) && \
								  ( ( a )[4] == ( b )[4] ) && ( ( a )[5] == ( b )[5] ) && \
								  ( ( a )[6] == ( b )[6] ) && ( ( a )[7] == ( b )[7] ) )

/* ------------------------------------------------------------------ */
/* level data                                                         */
/* ------------------------------------------------------------------ */

typedef struct rvRoom_s {
	char    name[32];
	float   mins[3];
	float   maxs[3];
	int     flags;          /* reserved for authoring (window / outdoor ...) */
} rvRoom_t;

typedef struct rvStats_s {
	int     numRooms;                   /* 0..RV_MAX_ROOMS                    */
	int     matrixLoaded;               /* .rvr loaded and validated          */
	int     isFull;                     /* no file: every room sees all       */
	unsigned int defCrc;                /* .rooms CRC stored in the .rvr      */
	int     numLeaves;                  /* size of the leaf -> room table     */
	byte    *leafRoom;                  /* [numLeaves], RV_ROOM_NONE hole     */
	unsigned int *view;                 /* [RV_MAX_ROOMS][RV_ROOM_WORDS]      */
	unsigned int fullRow[RV_ROOM_WORDS];
	int     numBlocks;                  /* registered doors / partitions      */
	unsigned int blockMask[RV_MAX_BLOCKS];
	char    blockName[RV_MAX_BLOCKS][32];
	rvRoom_t rooms[RV_MAX_ROOMS];
	char    error[128];
} rvStats_t;

extern rvStats_t rv;

/* ------------------------------------------------------------------ */
/* bit helpers that need a body (rv_misc.c)                           */
/* ------------------------------------------------------------------ */
int     RV_PopCount( unsigned int v );
int     RV_CountRooms( const unsigned int *mask );
int     RV_FirstRoom( const unsigned int *mask );
int     RV_NextRoom( const unsigned int *mask, int after );
rvBool  RV_BitIndexSet( const unsigned int *mask, int b );

/* ------------------------------------------------------------------ */
/* authoring file: .rooms                                             */
/*
	# comment
	room <name> <minx> <miny> <minz> <maxx> <maxy> <maxz> [flags]
	door <name> <room> [room...]        <- optional closed-door partition
*
* Returns 0 on success.  A room is an axis aligned box; an L-shaped room is
* several boxes with the same name (they are merged by name).
*/
/* ------------------------------------------------------------------ */
int     RV_LoadRooms( const char *text, int len );
void    RV_Free( void );
int     RV_NumRooms( void );
const rvRoom_t *RV_Room( int index );
int     RV_FindRoom( const char *name );

/* ------------------------------------------------------------------ */
/* matrix: .rvr file, loaded next to the .rooms definitions           */
/* ------------------------------------------------------------------ */
int     RV_LoadMatrix( const char *buf, int len );
int     RV_SaveMatrix( unsigned char *buf, int maxLen );
void    RV_BuildFullMatrix( void );
void    RV_BuildIdentityMatrix( void );

/* compares the CRC stored in the .rvr with the current .rooms text; on a
   mismatch it drops to the safe full matrix and returns 0 */
int     RV_VerifyDefCrc( const char *roomsText, int len );

const unsigned int *RV_ViewRow( int room );
const unsigned int *RV_FullRow( void );

/* ------------------------------------------------------------------ */
/* leaf -> room table (built by the server once the collision map is
   loaded; also produced by the offline compiler for reference)        */
/* ------------------------------------------------------------------ */
void    RV_SetLeafCount( int numLeaves );
void    RV_SetLeafRoom( int leaf, int room );
int     RV_LeafRoom( int leaf );

/* point -> room; RV_ROOM_NONE when outside every room.  O(log rooms). */
int     RV_PointRoom( const rvVec3 p );
int     RV_PointRoomEx( const float p[3] );

/* rooms touched by a box, up to RV_MAX_ENT_ROOMS (the user's 16) */
int     RV_BoxRooms( const float mins[3], const float maxs[3], unsigned int *out );
int     RV_BoxRoomsEx( const rvVec3 mins, const rvVec3 maxs, unsigned int *out );

/* mask forms */
void    RV_AddRoomBit( unsigned int *mask, int room );
void    RV_AddRoomBitByName( unsigned int *mask, const char *name );

/* ------------------------------------------------------------------ */
/* runtime                                                            */
/* ------------------------------------------------------------------ */
/* viewer row with every closed door/partition folded in; result is
   written to out (may alias nothing).  room == RV_ROOM_NONE => full. */
void    RV_View( int room, unsigned int *out );
int     RV_ViewTo( int room, unsigned int *out );   /* RV_View + count */

/* the actual entity test:
	 visible = rooms[ent] & view(playerRoom)
	           && ( ent->rvTeamMask & RV_TEAM_BIT( playerTeam ) )
   and, when the map has extra partitions registered, no closed partition
   between the viewer and the entity.  ent->rvRooms == 0 means "no room
   information" and falls back to the caller's legacy path.               */
rvBool  RV_EntityVisible( const unsigned int *viewRow, const unsigned int *entRooms );

/* doors / extra temporary partitions */
int     RV_AddBlock( const char *name, const unsigned int *rooms );
rvBool  RV_SetBlockClosed( const char *name, rvBool closed );
rvBool  RV_SetBlockClosedByIndex( int index, rvBool closed );
void    RV_CloseAllBlocks( void );
int     RV_NumBlocks( void );
const char *RV_BlockName( int index );

/* team-only rules (mines).
   RV_TeamMask( team ) -> a mask that only that team passes.
   RV_RuleTeam( rule, team ) adds the rule to a mask.  */
unsigned int RV_TeamMask( int team );
void    RV_RuleTeam( unsigned int *rule, int team );

/* statistics / diagnostics */
void    RV_Print( void ( *print )( const char *fmt, ... ) );
void    RV_DumpAscii( void ( *print )( const char *fmt, ... ), int maxRooms );
int     RV_CRC32( unsigned int crc, const void *data, int len );

#ifdef __cplusplus
}
#endif

#endif /* __ROOMVIS_H */
