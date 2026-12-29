# vdb.so: the four VDB plug-ins for mariadbd 11.8 (implementation plan doc 08).
# Built inside MariaDB's source tree as storage/vdb.

# The protocol codec, generated from vdb.proto and daemon.proto (D-81). MariaDB bundles no
# protobuf, so the build image's protoc and libprotobuf-lite are used.
FIND_PROGRAM(VDB_PROTOC protoc)
FIND_LIBRARY(VDB_PROTOBUF_LITE protobuf-lite)
IF(NOT VDB_PROTOC OR NOT VDB_PROTOBUF_LITE)
  MESSAGE(FATAL_ERROR "vdb.so needs protoc and libprotobuf-lite (protobuf-compiler, protobuf-lite-devel)")
ENDIF()
SET(VDB_GEN ${CMAKE_CURRENT_BINARY_DIR}/generated)
FILE(MAKE_DIRECTORY ${VDB_GEN}/common)
ADD_CUSTOM_COMMAND(
  OUTPUT ${VDB_GEN}/common/vdb.pb.cc ${VDB_GEN}/common/vdb.pb.h ${VDB_GEN}/common/daemon.pb.cc ${VDB_GEN}/common/daemon.pb.h
  COMMAND ${VDB_PROTOC} --proto_path=${CMAKE_CURRENT_SOURCE_DIR} --cpp_out=${VDB_GEN} common/vdb.proto common/daemon.proto
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/common/vdb.proto ${CMAKE_CURRENT_SOURCE_DIR}/common/daemon.proto
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  VERBATIM)
ADD_LIBRARY(vdb_protocol_lite STATIC ${VDB_GEN}/common/vdb.pb.cc ${VDB_GEN}/common/daemon.pb.cc)
SET_TARGET_PROPERTIES(vdb_protocol_lite PROPERTIES
  POSITION_INDEPENDENT_CODE ON CXX_STANDARD 20 EXCLUDE_FROM_ALL ON)
TARGET_INCLUDE_DIRECTORIES(vdb_protocol_lite SYSTEM PUBLIC ${VDB_GEN})
TARGET_COMPILE_OPTIONS(vdb_protocol_lite PRIVATE -w)

SET(VDB_SOURCES
  plugin.cc
  common/conn.cc
  common/proto.cc
  common/errors.cc
  common/session.cc
  storage/ha_vdb.cc
  storage/hton.cc
  storage/scan.cc
  storage/interleave.cc
  storage/mrr.cc
  storage/rows.cc
  storage/keys.cc
  storage/cond.cc
  storage/write.cc
  storage/ddl.cc
  storage/fk.cc
  storage/stats.cc
  storage/lockfacts.cc
  storage/images.cc
  auth/relay.cc
  auth/rsa.cc
  auth/caching_sha2.cc
  auth/native.cc
  statements/audit.cc
  statements/scan.cc
  statements/query.cc
  statements/status.cc
  statements/connection.cc
  statements/eventpool.cc
)

MYSQL_ADD_PLUGIN(vdb ${VDB_SOURCES}
  STORAGE_ENGINE MODULE_ONLY MODULE_OUTPUT_NAME "vdb"
  LINK_LIBRARIES vdb_protocol_lite ${VDB_PROTOBUF_LITE} ${SSL_LIBRARIES} ${CRYPTO_LIBRARY})
IF(TARGET vdb)
  SET_TARGET_PROPERTIES(vdb PROPERTIES CXX_STANDARD 20)
  TARGET_COMPILE_DEFINITIONS(vdb PRIVATE MYSQL_SERVER)
  # Our own headers by their path in src/ ("common/conn.h"), wherever src/ is.
  TARGET_INCLUDE_DIRECTORIES(vdb BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  # CI turns every compiler warning in vdb.so's own sources into an error, so a
  # warning in our code cannot hide among MariaDB's. Release builds leave it
  # off, so a newer compiler never breaks a release.
  OPTION(VDB_WERROR "Treat warnings in vdb.so's sources as errors" OFF)
  IF(VDB_WERROR)
    TARGET_COMPILE_OPTIONS(vdb PRIVATE -Werror)
  ENDIF()
ENDIF()
