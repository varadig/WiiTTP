#ifndef WIITTP_RAWTCP_H
#define WIITTP_RAWTCP_H

/*
 * Raw TCP protocol (port 8081), all integers big-endian, one request per connection:
 *
 *   request : [ACTION u8][PATH_LEN u16][PATH bytes][FILE_SIZE u64][RAW_BYTES...]
 *   reply   : [STATUS u8][VALUE u64]
 *
 *   'U' upload   FILE_SIZE = byte count. Server replies once ("go", VALUE 0) before the
 *                client streams RAW_BYTES, then again with VALUE = bytes written.
 *   'D' download FILE_SIZE = resume offset. Reply VALUE = bytes that follow, then the data.
 *   'R' remove   file or empty directory.
 *   'M' mkdir    succeeds if it already exists.
 *
 *   STATUS: 0 ok, 1 bad request, 2 not found, 3 I/O error, 4 path not allowed, 5 network
 */
void raw_handle(int s, const char *peer);

#endif
