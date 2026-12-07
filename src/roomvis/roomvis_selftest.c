/*
===========================================================================

RoomVis host-side self test

Builds the core module without the engine (the fallback types in
roomvis.h) and checks every invariant the server relies on:

  - .rooms parsing (including multi-box rooms and the door directive)
  - matrix build / save / load round trip, reflexivity, fallback paths
  - view rows with closed temporary partitions folded in
  - point -> room and box -> rooms classification
  - the leaf table and the entity visibility predicate
  - CRC32 compatibility with zlib.crc32 (the offline tool's checksum)

Run:  roomvis_selftest.exe
Exit: 0 = all passed, 1 = failures

===========================================================================
*/

#include "roomvis.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int testsRun = 0;
static int testsFailed = 0;

#define CHECK( cond, what ) \
	do { \
		testsRun++; \
		if ( !( cond ) ) { \
			testsFailed++; \
			printf( "FAIL %-58s (%s:%d)\n", what, __FILE__, __LINE__ ); \
		} \
	} while ( 0 )

#define CHECK_INT( got, want, what ) \
	do { \
		int g_ = ( int )( got ), w_ = ( int )( want ); \
		testsRun++; \
		if ( g_ != w_ ) { \
			testsFailed++; \
			printf( "FAIL %-45s got %d want %d (%s:%d)\n", what, g_, w_, __FILE__, __LINE__ ); \
		} \
	} while ( 0 )

/* ------------------------------------------------------------------ */

static const char *testRooms =
	"# a tiny two-storey building\n"
	"\n"
	"room hall      0 0 0    256 256 128\n"
	"room kitchen   256 0 0  512 256 128\n"
	"room upstairs  0 0 128  512 256 256\n"
	"door kitchen_door kitchen upstairs\n";

static void testParse( void ) {
	int ok;

	ok = RV_LoadRooms( testRooms, ( int )strlen( testRooms ) );
	CHECK( ok, "RV_LoadRooms returns success" );
	CHECK_INT( RV_NumRooms(), 3, "three rooms" );
	CHECK_INT( RV_FindRoom( "hall" ), 0, "hall is room 0" );
	CHECK_INT( RV_FindRoom( "kitchen" ), 1, "kitchen is room 1" );
	CHECK_INT( RV_FindRoom( "upstairs" ), 2, "upstairs is room 2" );
	CHECK_INT( RV_FindRoom( "nope" ), -1, "unknown room is -1" );
	CHECK_INT( RV_NumBlocks(), 1, "one door parsed" );
	CHECK( !strcmp( RV_BlockName( 0 ), "kitchen_door" ), "door name" );
	CHECK( rv.numRooms == 3 && !rv.isFull, "not in full fallback" );
	CHECK( rv.error[0] == 0, "no error recorded" );

	/* name matching is case insensitive (map entity text is not normalized) */
	CHECK_INT( RV_FindRoom( "HALL" ), 0, "case insensitive lookup" );
}

static void testMultiBoxRoom( void ) {
	const char *text =
		"room L     0 0 0    128 128 128\n"
		"room L   128 0 0    256 128 128\n";
	float inside[3] = { 200, 60, 32 };
	float outside[3] = { 60, 200, 32 };
	int r;

	CHECK( RV_LoadRooms( text, ( int )strlen( text ) ), "L-shaped rooms loaded" );
	CHECK_INT( RV_NumRooms(), 1, "two boxes merged into one room" );
	r = RV_PointRoomEx( inside );
	CHECK_INT( r, 0, "point in second box of the L" );
	r = RV_PointRoomEx( outside );
	CHECK_INT( r, RV_ROOM_NONE, "point outside the L" );
}

static void testErrors( void ) {
	CHECK( !RV_LoadRooms( "room broken 0 0 0\n", 17 ), "short room line rejected" );
	CHECK( rv.isFull, "failed parse falls back to full matrix" );
	CHECK( !RV_LoadRooms( "room x 0 0 0 1 1 1\ndoor d nosuch\n", 34 ),
		   "unknown door room rejected" );
	CHECK( !RV_LoadRooms( "room x 10 0 0 5 5 5\n", 23 ), "inverted bounds rejected" );
}

static void testMatrix( void ) {
	unsigned char *buf;
	int len;
	unsigned int row[RV_ROOM_WORDS];

	RV_LoadRooms( testRooms, ( int )strlen( testRooms ) );

	/* hall (0) sees kitchen (1); upstairs (2) is sealed */
	RV_BIT_SET( &rv.view[0 * RV_ROOM_WORDS], 0 );
	RV_BIT_SET( &rv.view[0 * RV_ROOM_WORDS], 1 );
	RV_BIT_SET( &rv.view[1 * RV_ROOM_WORDS], 0 );
	RV_BIT_SET( &rv.view[1 * RV_ROOM_WORDS], 1 );
	RV_BIT_SET( &rv.view[2 * RV_ROOM_WORDS], 2 );

	RV_View( 0, row );
	CHECK_INT( RV_CountRooms( row ), 2, "hall sees 2 rooms" );
	CHECK_INT( RV_ViewTo( 2, row ), 1, "upstairs sees 1 room" );
	CHECK_INT( RV_FirstRoom( row ), 2, "first room of upstairs" );
	CHECK_INT( RV_NextRoom( row, 2 ), -1, "no room after upstairs" );
	CHECK( RV_EntityVisible( row, rv.view ), "entity visible in its room" );

	/* save/load round trip, no blocks folded in */
	buf = ( unsigned char * )malloc( 24 + 3 * RV_ROOM_BYTES );
	len = RV_SaveMatrix( buf, ( int )( 24 + 3 * RV_ROOM_BYTES ) );
	CHECK_INT( len, 24 + 3 * RV_ROOM_BYTES, "matrix size" );
	CHECK( RV_LoadMatrix( ( const char * )buf, len ), "matrix reload" );

	RV_View( 0, row );
	CHECK_INT( RV_CountRooms( row ), 2, "reloaded hall row" );
	RV_View( 2, row );
	CHECK_INT( RV_CountRooms( row ), 1, "reloaded upstairs row" );

	/* wrong room count must not be trusted */
	RV_LoadRooms( "room a 0 0 0 1 1 1\nroom b 2 2 2 3 3 3\nroom c 4 4 4 5 5 5\n"
				  "room d 6 6 6 7 7 7\n", 78 );
	CHECK( !RV_LoadMatrix( ( const char * )buf, len ), "stale matrix rejected" );
	CHECK( rv.isFull, "stale matrix falls back to full" );
	free( buf );
}

static void testDoors( void ) {
	unsigned int row[RV_ROOM_WORDS];
	unsigned int mask[RV_ROOM_WORDS];
	int hall, kitchen, upstairs;

	RV_LoadRooms( testRooms, ( int )strlen( testRooms ) );
	hall = RV_FindRoom( "hall" );
	kitchen = RV_FindRoom( "kitchen" );
	upstairs = RV_FindRoom( "upstairs" );

	/* an empty partition would blind nothing and is rejected */
	CHECK_INT( RV_AddBlock( "door_a", 0 ), -1, "empty partition rejected" );

	/* the declared door blocks the far side (kitchen) */
	RV_MASK_ZERO( mask );
	RV_BIT_SET( mask, kitchen );
	CHECK_INT( RV_AddBlock( "door_a", mask ), 1, "register a second partition" );
	CHECK( RV_SetBlockClosed( "door_a", qtrue ), "close partition" );

	RV_View( hall, row );
	CHECK( !RV_BIT_TEST( row, kitchen ), "closed door removes kitchen from the view" );
	CHECK( RV_BIT_TEST( row, hall ), "hall is still visible" );
	CHECK( RV_BIT_TEST( row, upstairs ), "upstairs is unaffected" );

	/* a partition that also covers the viewer's own room must not blind him */
	RV_SetBlockClosed( "door_a", qfalse );
	RV_MASK_ZERO( mask );
	RV_BIT_SET( mask, hall );
	RV_BIT_SET( mask, kitchen );
	RV_AddBlock( "door_own", mask );
	RV_SetBlockClosed( "door_own", qtrue );
	RV_View( hall, row );
	CHECK( RV_BIT_TEST( row, hall ), "own room survives a closed partition" );
	CHECK( !RV_BIT_TEST( row, kitchen ), "far room is still folded out" );

	RV_SetBlockClosed( "door_own", qfalse );
	RV_SetBlockClosed( "kitchen_door", qfalse );
	RV_View( hall, row );
	CHECK_INT( RV_CountRooms( row ), 3, "reopened doors restore the view" );

	/* viewer outside every room: full row minus closed doors */
	RV_SetBlockClosed( "door_a", qtrue );
	RV_View( RV_ROOM_NONE, row );
	CHECK( !RV_BIT_TEST( row, kitchen ), "outside viewer still honours closed doors" );
	CHECK( RV_BIT_TEST( row, hall ) && RV_BIT_TEST( row, upstairs ),
		   "outside viewer sees the rest" );
}

static void testPoints( void ) {
	float hall[3] = { 100, 100, 40 };
	float kitchen[3] = { 400, 100, 40 };
	float upstairs[3] = { 100, 100, 200 };
	float outside[3] = { 900, 900, 40 };
	unsigned int mask[RV_ROOM_WORDS];
	float mins[3], maxs[3];

	RV_LoadRooms( testRooms, ( int )strlen( testRooms ) );
	CHECK_INT( RV_PointRoomEx( hall ), 0, "point -> hall" );
	CHECK_INT( RV_PointRoomEx( kitchen ), 1, "point -> kitchen" );
	CHECK_INT( RV_PointRoomEx( upstairs ), 2, "point -> upstairs" );
	CHECK_INT( RV_PointRoomEx( outside ), RV_ROOM_NONE, "point -> none" );

	mins[0] = 240; mins[1] = 60; mins[2] = 10;
	maxs[0] = 280; maxs[1] = 90; maxs[2] = 20;
	CHECK_INT( RV_BoxRooms( mins, maxs, mask ), 2, "straddling box touches hall+kitchen" );
	CHECK( RV_BIT_TEST( mask, 0 ) && RV_BIT_TEST( mask, 1 ), "both rooms set" );

	RV_MASK_ZERO( mask );
	RV_AddRoomBitByName( mask, "upstairs" );
	CHECK( RV_BIT_TEST( mask, 2 ), "AddRoomBitByName" );
	RV_AddRoomBitByName( mask, "missing" );
	CHECK_INT( RV_CountRooms( mask ), 1, "unknown name ignored" );
}

static void testLeafTable( void ) {
	RV_LoadRooms( testRooms, ( int )strlen( testRooms ) );
	RV_SetLeafCount( 4 );
	CHECK_INT( rv.numLeaves, 4, "leaf table allocated" );
	RV_SetLeafRoom( 0, 0 );
	RV_SetLeafRoom( 1, 1 );
	RV_SetLeafRoom( 2, RV_ROOM_NONE );
	RV_SetLeafRoom( 3, 99 );
	CHECK_INT( RV_LeafRoom( 0 ), 0, "leaf 0 -> hall" );
	CHECK_INT( RV_LeafRoom( 2 ), RV_ROOM_NONE, "leaf 2 -> none" );
	CHECK_INT( RV_LeafRoom( 3 ), RV_ROOM_NONE, "out of range room clamped" );
	CHECK_INT( RV_LeafRoom( 77 ), RV_ROOM_NONE, "leaf out of table" );
}

static void testTeamRules( void ) {
	unsigned int rule;

	rule = 0;
	RV_RuleTeam( &rule, 1 );
	RV_RuleTeam( &rule, 2 );
	CHECK( rule & RV_TeamMask( 1 ), "team 1 passes" );
	CHECK( rule & RV_TeamMask( 2 ), "team 2 passes" );
	CHECK( !( rule & RV_TeamMask( 3 ) ), "team 3 does not" );
}

static void testCrc( void ) {
	/* zlib.crc32( b"" ) == 0, crc32( b"123456789" ) == 0xCBF43926 */
	CHECK_INT( RV_CRC32( 0, "", 0 ), 0, "crc32 empty" );
	CHECK_INT( RV_CRC32( 0, "123456789", 9 ), 0xCBF43926, "crc32 check value" );
}

static void testFallbacks( void ) {
	unsigned int row[RV_ROOM_WORDS];

	CHECK( RV_LoadRooms( "", 0 ), "empty definitions accepted" );
	CHECK( rv.isFull, "empty definitions -> full" );
	RV_View( 0, row );
	CHECK( RV_MASK_CONTAINS( row, rv.FullRow() ), "fallback row is full" );

	RV_LoadRooms( testRooms, ( int )strlen( testRooms ) );
	RV_BuildIdentityMatrix();
	RV_View( 1, row );
	CHECK_INT( RV_CountRooms( row ), 1, "identity matrix sees only itself" );

	RV_Free();
	CHECK_INT( RV_NumRooms(), 0, "free clears rooms" );
	CHECK_INT( RV_NumBlocks(), 0, "free clears blocks" );
}

/* ------------------------------------------------------------------ */

int main( void ) {
	printf( "RoomVis self test\n" );
	printf( "-----------------\n" );

	testParse();
	testMultiBoxRoom();
	testErrors();
	testMatrix();
	testDoors();
	testPoints();
	testLeafTable();
	testTeamRules();
	testCrc();
	testFallbacks();

	printf( "-----------------\n" );
	printf( "%d checks, %d failed\n", testsRun, testsFailed );
	return testsFailed ? 1 : 0;
}
