/* SDK-free guest declarations for the Apple libxpc calls used by this test. */
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef void *xobj;
extern char _xpc_type_dictionary, _xpc_type_connection, _xpc_type_bool, _xpc_type_int64;
extern char _xpc_type_uint64, _xpc_type_string, _xpc_type_error;
extern void *xpc_get_type(xobj);
extern xobj xpc_retain(xobj);
extern void xpc_release(xobj);
extern xobj xpc_connection_create_mach_service(const char *, void *, uint64_t);
extern void xpc_connection_set_target_queue(xobj, void *);
extern void xpc_connection_set_event_handler(xobj, void (^)(xobj));
extern void xpc_connection_resume(xobj);
extern void xpc_connection_cancel(xobj);
extern void xpc_connection_send_barrier(xobj, void (^)(void));
extern void xpc_connection_send_message(xobj, xobj);
extern xobj xpc_dictionary_create_empty(void);
extern xobj xpc_dictionary_create_reply(xobj);
extern size_t xpc_dictionary_get_count(xobj);
extern xobj xpc_dictionary_get_value(xobj, const char *);
extern const char *xpc_dictionary_get_string(xobj, const char *);
extern uint64_t xpc_dictionary_get_uint64(xobj, const char *);
extern _Bool xpc_dictionary_get_bool(xobj, const char *);
extern void xpc_dictionary_set_string(xobj, const char *, const char *);
extern void xpc_dictionary_set_data(xobj, const char *, const void *, size_t);
extern void xpc_dictionary_set_uint64(xobj, const char *, uint64_t);
extern void xpc_dictionary_set_int64(xobj, const char *, int64_t);
extern void xpc_dictionary_set_value(xobj, const char *, xobj);
extern xobj xpc_array_create(const xobj *, size_t);
