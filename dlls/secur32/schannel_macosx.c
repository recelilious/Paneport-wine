/*
 * Mac OS X Secure Transport implementation of the schannel (SSL/TLS) provider.
 *
 * Copyright 2005 Juan Lang
 * Copyright 2008 Henri Verbeet
 * Changed for Paneport on 2026-12-22: brought back from the parent of 441ef40813cc for today's interface, iOS, own certificates and a client's ALPN.
 * Changed for Paneport on 2026-12-23: frees the sessions and credentials that a process leaves at its end, and counts the locks.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <arpa/inet.h>
#ifdef __APPLE__
#include <Security/Security.h>
#include <Security/SecureTransport.h>
#endif

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "sspi.h"
#include "schannel.h"
#include "lmcons.h"
#include "winreg.h"
#include "bcrypt.h"
#include "winternl.h"

#include "wine/unixlib.h"
#include "wine/unix_process.h"
#include "wine/list.h"
#include "wine/debug.h"
#include "secur32_priv.h"

#if defined(__APPLE__) && !defined(SONAME_LIBGNUTLS)

WINE_DEFAULT_DEBUG_CHANNEL(secur32);

/* Apple deprecates Secure Transport in favor of Network.framework, which owns the connection and so
 * cannot serve schannel, where the program moves the bytes. */
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

struct schan_buffers
{
    SIZE_T offset;
    SIZE_T limit;
    const SecBufferDesc *desc;
    int current_buffer_idx;
};

/* What a process has here, in its record (wine/unix_process.h). A process that ends gives nothing back
 * itself, and in single-process mode the host's process goes on, so what is left then is freed from here. */
struct schannel_process
{
    pthread_mutex_t mutex;       /* guards the two lists */
    struct list sessions;
    struct list credentials;
};

struct mac_credentials
{
    struct list entry;           /* in the process's list */
    CFArrayRef certs;            /* what SSLSetCertificate() takes */
};

struct mac_session
{
    struct list entry;           /* in the process's list */
    SSLContextRef context;
    BOOL server;
    pthread_mutex_t mutex;       /* a program may encrypt and decrypt in two threads, a context allows one */
    struct schan_buffers in;
    struct schan_buffers out;
    BYTE *pending;               /* what Secure Transport wrote while the program gave no room for it */
    SIZE_T pending_size;
    BOOL protocols;              /* whether the client offers application protocols */
    CFArrayRef peer_chain;
};

static struct schannel_process *get_schannel_process(void)
{
    return get_unix_process()->libs[UNIX_PROCESS_SECUR32];
}

static void add_to_process(struct list *list, struct list *entry)
{
    struct schannel_process *process = get_schannel_process();

    unix_mutex_lock( &process->mutex );
    list_add_tail( list, entry );
    unix_mutex_unlock( &process->mutex );
}

static void remove_from_process(struct list *entry)
{
    struct schannel_process *process = get_schannel_process();

    unix_mutex_lock( &process->mutex );
    list_remove( entry );
    unix_mutex_unlock( &process->mutex );
}

static inline struct mac_session *session_from_handle(UINT64 handle)
{
    return (struct mac_session *)(ULONG_PTR)handle;
}

static inline struct mac_credentials *credentials_from_handle(UINT64 handle)
{
    return (struct mac_credentials *)(ULONG_PTR)handle;
}

static void init_schan_buffers(struct schan_buffers *s, const SecBufferDesc *desc)
{
    s->offset = 0;
    s->limit = ~0UL;
    s->desc = desc;
    s->current_buffer_idx = -1;
}

/* Returns the room or the data at the current position, at most *count bytes, or NULL at the end. */
static char *get_buffer(struct schan_buffers *s, SIZE_T *count)
{
    SIZE_T max_count = 0;

    if (!s->desc) return NULL;

    if (s->current_buffer_idx != -1)
        max_count = min( s->desc->pBuffers[s->current_buffer_idx].cbBuffer - s->offset, s->limit );

    while (!max_count)
    {
        if (s->current_buffer_idx + 1 >= (int)s->desc->cBuffers) return NULL;
        s->current_buffer_idx++;
        s->offset = 0;
        max_count = min( s->desc->pBuffers[s->current_buffer_idx].cbBuffer, s->limit );
    }

    if (*count > max_count) *count = max_count;
    if (s->limit != ~0UL) s->limit -= *count;
    return (char *)s->desc->pBuffers[s->current_buffer_idx].pvBuffer + s->offset;
}

static OSStatus pull_adapter(SSLConnectionRef transport, void *buff, size_t *buff_len)
{
    struct mac_session *s = (struct mac_session *)transport;
    size_t received = 0;

    while (received < *buff_len)
    {
        SIZE_T count = *buff_len - received;
        const char *data = get_buffer( &s->in, &count );

        if (!data)
        {
            TRACE( "pulled %zu of %zu bytes\n", received, *buff_len );
            *buff_len = received;
            return errSSLWouldBlock;
        }
        memcpy( (char *)buff + received, data, count );
        s->in.offset += count;
        received += count;
    }
    TRACE( "pulled %zu bytes\n", received );
    return noErr;
}

static SIZE_T write_output(struct mac_session *s, const void *data, SIZE_T size)
{
    SIZE_T written = 0;

    while (written < size)
    {
        SIZE_T count = size - written;
        char *room = get_buffer( &s->out, &count );

        if (!room) break;
        memcpy( room, (const char *)data + written, count );
        s->out.offset += count;
        written += count;
    }
    return written;
}

/* Never blocks: what has no room waits for the next call of the program that takes output. */
static OSStatus push_adapter(SSLConnectionRef transport, const void *buff, size_t *buff_len)
{
    struct mac_session *s = (struct mac_session *)transport;
    SIZE_T written = 0, left;
    BYTE *pending;

    if (!s->pending_size) written = write_output( s, buff, *buff_len );
    if ((left = *buff_len - written))
    {
        if (!(pending = realloc( s->pending, s->pending_size + left )))
        {
            *buff_len = written;
            return errSecAllocate;
        }
        memcpy( pending + s->pending_size, (const char *)buff + written, left );
        s->pending = pending;
        s->pending_size += left;
    }
    TRACE( "pushed %zu bytes, %lu wait\n", *buff_len, (unsigned long)s->pending_size );
    return noErr;
}

static void flush_pending(struct mac_session *s)
{
    SIZE_T written;

    if (!s->pending_size) return;
    written = write_output( s, s->pending, s->pending_size );
    s->pending_size -= written;
    memmove( s->pending, s->pending + written, s->pending_size );
}

static const struct
{
    DWORD flags;
    SSLProtocol version;
}
protocol_versions[] =  /* oldest first */
{
    { SP_PROT_TLS1_0_CLIENT | SP_PROT_TLS1_0_SERVER, kTLSProtocol1 },
    { SP_PROT_TLS1_1_CLIENT | SP_PROT_TLS1_1_SERVER, kTLSProtocol11 },
    { SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_2_SERVER, kTLSProtocol12 },
};

/* Secure Transport has no TLS 1.3. It has DTLS 1.0 only, whose timers need a program's help that schannel
 * does not give, and SSL 3.0 is broken (RFC 7568), so none of the three is offered. */
static NTSTATUS schan_get_enabled_protocols( void *args )
{
    DWORD i, flags = 0;

    for (i = 0; i < ARRAY_SIZE(protocol_versions); i++) flags |= protocol_versions[i].flags;
    return flags;
}

static void free_session(struct mac_session *s)
{
    if (s->context) CFRelease( s->context );
    if (s->peer_chain) CFRelease( s->peer_chain );
    pthread_mutex_destroy( &s->mutex );
    free( s->pending );
    free( s );
}

static NTSTATUS schan_create_session( void *args )
{
    const struct create_session_params *params = args;
    const schan_credentials *cred = params->cred;
    SSLProtocol min_version = kSSLProtocolUnknown, max_version = kSSLProtocolUnknown;
    struct mac_session *s;
    OSStatus status;
    DWORD i;

    *params->session = 0;

    for (i = 0; i < ARRAY_SIZE(protocol_versions); i++)
    {
        if (!(cred->enabled_protocols & protocol_versions[i].flags)) continue;
        if (min_version == kSSLProtocolUnknown) min_version = protocol_versions[i].version;
        max_version = protocol_versions[i].version;
    }
    if (max_version == kSSLProtocolUnknown) return STATUS_NOT_SUPPORTED;

    if (!(s = calloc( 1, sizeof(*s) ))) return STATUS_NO_MEMORY;
    pthread_mutex_init( &s->mutex, NULL );
    s->server = cred->credential_use == SECPKG_CRED_INBOUND;

    if (!(s->context = SSLCreateContext( NULL, s->server ? kSSLServerSide : kSSLClientSide, kSSLStreamType )))
    {
        free_session( s );
        return STATUS_NO_MEMORY;
    }

    if ((status = SSLSetConnection( s->context, s )) ||
        (status = SSLSetIOFuncs( s->context, pull_adapter, push_adapter )) ||
        (status = SSLSetProtocolVersionMin( s->context, min_version )) ||
        (status = SSLSetProtocolVersionMax( s->context, max_version )) ||
        /* A message of the program is one record, whose size it has counted. */
        (status = SSLSetSessionOption( s->context, kSSLSessionOptionSendOneByteRecord, false )) ||
        /* As on Windows the program judges the server's certificate, or schannel's caller does. */
        (!s->server && (status = SSLSetSessionOption( s->context, kSSLSessionOptionBreakOnServerAuth, true ))) ||
        (cred->credentials &&
         (status = SSLSetCertificate( s->context, credentials_from_handle( cred->credentials )->certs ))))
    {
        ERR( "failed to set up the session: %d\n", (int)status );
        free_session( s );
        return STATUS_INTERNAL_ERROR;
    }

    add_to_process( &get_schannel_process()->sessions, &s->entry );
    *params->session = (ULONG_PTR)s;
    return STATUS_SUCCESS;
}

static NTSTATUS schan_dispose_session( void *args )
{
    const struct session_params *params = args;
    struct mac_session *s = session_from_handle( params->session );

    remove_from_process( &s->entry );
    free_session( s );
    return STATUS_SUCCESS;
}

static NTSTATUS schan_set_session_target( void *args )
{
    const struct set_session_target_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    struct in6_addr addr;

    /* The extension takes names only (RFC 6066 section 3). */
    if (inet_pton( AF_INET, params->target, &addr ) == 1 || inet_pton( AF_INET6, params->target, &addr ) == 1)
        return STATUS_SUCCESS;
    SSLSetPeerDomainName( s->context, params->target, strlen( params->target ) );
    return STATUS_SUCCESS;
}

static NTSTATUS schan_handshake( void *args )
{
    const struct handshake_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    OSStatus err;
    NTSTATUS status;

    unix_mutex_lock( &s->mutex );
    init_schan_buffers( &s->in, params->input );
    s->in.limit = params->input_size;
    init_schan_buffers( &s->out, params->output );
    flush_pending( s );

    if (params->control_token)
    {
        if (params->alert_number != TLS1_ALERT_CLOSE_NOTIFY)
            FIXME( "alert %u goes out as a close notification\n", params->alert_number );
        err = SSLClose( s->context );
        if (err) WARN( "SSLClose failed: %d\n", (int)err );
        status = err ? SEC_E_INTERNAL_ERROR : SEC_E_OK;
    }
    else
    {
        do err = SSLHandshake( s->context );
        while (err == errSSLPeerAuthCompleted);

        if (!err) status = SEC_E_OK;
        else if (err == errSSLWouldBlock) status = SEC_I_CONTINUE_NEEDED;
        else
        {
            WARN( "SSLHandshake failed: %d\n", (int)err );
            status = SEC_E_INTERNAL_ERROR;
        }
    }
    if (status == SEC_E_OK && s->pending_size) status = SEC_I_CONTINUE_NEEDED;

    *params->input_offset = s->in.offset;
    *params->output_buffer_idx = s->out.current_buffer_idx;
    *params->output_offset = s->out.offset;
    init_schan_buffers( &s->in, NULL );
    init_schan_buffers( &s->out, NULL );
    unix_mutex_unlock( &s->mutex );
    return status;
}

enum cipher_kx { KX_RSA, KX_DHE, KX_ECDHE };
enum cipher_auth { AUTH_RSA, AUTH_ECDSA };

static const struct cipher_suite
{
    unsigned int     suite;
    enum cipher_kx   kx;
    enum cipher_auth auth;
    ALG_ID           cipher;
    unsigned int     bits;
    unsigned int     block_size;  /* in bytes */
    ALG_ID           hash;
    unsigned int     hash_bits;
    const char      *cipher_name;
    const char      *hash_name;
    const char      *name;
}
cipher_suites[] =
{
#define SUITE_KX(id, kx, kx_name, auth, alg, bits, block, cipher_name, cipher_str, hash, hash_bits, hash_str) \
    { id, KX_ ## kx, AUTH_ ## auth, alg, bits, block, hash, hash_bits, cipher_name, hash_str, \
      "TLS_" kx_name "_WITH_" cipher_str "_" hash_str }
#define CBC(id, kx, kx_name, auth, bits, hash, hash_bits, hash_str) \
    SUITE_KX(id, kx, kx_name, auth, CALG_AES_ ## bits, bits, 16, "AES", "AES_" #bits "_CBC", hash, hash_bits, hash_str)
#define GCM(id, kx, kx_name, auth, bits, hash, hash_bits, hash_str) \
    SUITE_KX(id, kx, kx_name, auth, CALG_AES_ ## bits, bits, 16, "AES", "AES_" #bits "_GCM", hash, hash_bits, hash_str)
#define DES3(id, kx, kx_name, auth) \
    SUITE_KX(id, kx, kx_name, auth, CALG_3DES, 168, 8, "3DES", "3DES_EDE_CBC", CALG_SHA1, 160, "SHA")
#define CHACHA(id, kx, kx_name, auth) \
    SUITE_KX(id, kx, kx_name, auth, 0, 256, 1, "CHACHA20_POLY1305", "CHACHA20_POLY1305", CALG_SHA_256, 256, "SHA256")

    GCM(0xc02b, ECDHE, "ECDHE_ECDSA", ECDSA, 128, CALG_SHA_256, 256, "SHA256"),
    GCM(0xc02c, ECDHE, "ECDHE_ECDSA", ECDSA, 256, CALG_SHA_384, 384, "SHA384"),
    GCM(0xc02f, ECDHE, "ECDHE_RSA",   RSA,   128, CALG_SHA_256, 256, "SHA256"),
    GCM(0xc030, ECDHE, "ECDHE_RSA",   RSA,   256, CALG_SHA_384, 384, "SHA384"),
    CHACHA(0xcca8, ECDHE, "ECDHE_RSA", RSA),
    CHACHA(0xcca9, ECDHE, "ECDHE_ECDSA", ECDSA),
    CBC(0xc023, ECDHE, "ECDHE_ECDSA", ECDSA, 128, CALG_SHA_256, 256, "SHA256"),
    CBC(0xc024, ECDHE, "ECDHE_ECDSA", ECDSA, 256, CALG_SHA_384, 384, "SHA384"),
    CBC(0xc027, ECDHE, "ECDHE_RSA",   RSA,   128, CALG_SHA_256, 256, "SHA256"),
    CBC(0xc028, ECDHE, "ECDHE_RSA",   RSA,   256, CALG_SHA_384, 384, "SHA384"),
    CBC(0xc009, ECDHE, "ECDHE_ECDSA", ECDSA, 128, CALG_SHA1, 160, "SHA"),
    CBC(0xc00a, ECDHE, "ECDHE_ECDSA", ECDSA, 256, CALG_SHA1, 160, "SHA"),
    CBC(0xc013, ECDHE, "ECDHE_RSA",   RSA,   128, CALG_SHA1, 160, "SHA"),
    CBC(0xc014, ECDHE, "ECDHE_RSA",   RSA,   256, CALG_SHA1, 160, "SHA"),
    GCM(0x009e, DHE,   "DHE_RSA",     RSA,   128, CALG_SHA_256, 256, "SHA256"),
    GCM(0x009f, DHE,   "DHE_RSA",     RSA,   256, CALG_SHA_384, 384, "SHA384"),
    CBC(0x0067, DHE,   "DHE_RSA",     RSA,   128, CALG_SHA_256, 256, "SHA256"),
    CBC(0x006b, DHE,   "DHE_RSA",     RSA,   256, CALG_SHA_256, 256, "SHA256"),
    CBC(0x0033, DHE,   "DHE_RSA",     RSA,   128, CALG_SHA1, 160, "SHA"),
    CBC(0x0039, DHE,   "DHE_RSA",     RSA,   256, CALG_SHA1, 160, "SHA"),
    GCM(0x009c, RSA,   "RSA",         RSA,   128, CALG_SHA_256, 256, "SHA256"),
    GCM(0x009d, RSA,   "RSA",         RSA,   256, CALG_SHA_384, 384, "SHA384"),
    CBC(0x003c, RSA,   "RSA",         RSA,   128, CALG_SHA_256, 256, "SHA256"),
    CBC(0x003d, RSA,   "RSA",         RSA,   256, CALG_SHA_256, 256, "SHA256"),
    CBC(0x002f, RSA,   "RSA",         RSA,   128, CALG_SHA1, 160, "SHA"),
    CBC(0x0035, RSA,   "RSA",         RSA,   256, CALG_SHA1, 160, "SHA"),
    DES3(0xc008, ECDHE, "ECDHE_ECDSA", ECDSA),
    DES3(0xc012, ECDHE, "ECDHE_RSA", RSA),
    DES3(0x0016, DHE, "DHE_RSA", RSA),
    DES3(0x000a, RSA, "RSA", RSA),

#undef CHACHA
#undef DES3
#undef GCM
#undef CBC
#undef SUITE_KX
};

static const struct cipher_suite *get_cipher_suite(struct mac_session *s)
{
    SSLCipherSuite suite;
    OSStatus status;
    unsigned int i;

    unix_mutex_lock( &s->mutex );
    status = SSLGetNegotiatedCipher( s->context, &suite );
    unix_mutex_unlock( &s->mutex );
    if (status)
    {
        WARN( "SSLGetNegotiatedCipher failed: %d\n", (int)status );
        return NULL;
    }
    for (i = 0; i < ARRAY_SIZE(cipher_suites); i++)
        if (cipher_suites[i].suite == suite) return &cipher_suites[i];
    FIXME( "unknown cipher suite %#x\n", (unsigned int)suite );
    return NULL;
}

static DWORD get_protocol(struct mac_session *s, DWORD *version)
{
    SSLProtocol protocol;
    DWORD flags;

    unix_mutex_lock( &s->mutex );
    if (SSLGetNegotiatedProtocolVersion( s->context, &protocol )) protocol = kSSLProtocolUnknown;
    unix_mutex_unlock( &s->mutex );
    switch (protocol)
    {
    case kTLSProtocol1:  *version = 0x301; flags = SP_PROT_TLS1_0_CLIENT | SP_PROT_TLS1_0_SERVER; break;
    case kTLSProtocol11: *version = 0x302; flags = SP_PROT_TLS1_1_CLIENT | SP_PROT_TLS1_1_SERVER; break;
    case kTLSProtocol12: *version = 0x303; flags = SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_2_SERVER; break;
    default:
        FIXME( "unknown protocol %d\n", (int)protocol );
        *version = 0;
        return 0;
    }
    return flags & (s->server ? SP_PROT_X_SERVERS : SP_PROT_X_CLIENTS);
}

static NTSTATUS schan_get_session_cipher_block_size( void *args )
{
    const struct session_params *params = args;
    const struct cipher_suite *suite = get_cipher_suite( session_from_handle( params->session ) );

    return suite ? suite->block_size : 0;
}

static NTSTATUS schan_get_max_message_size( void *args )
{
    return 1 << 14;  /* RFC 5246 section 6.2.1 */
}

static NTSTATUS schan_get_connection_info( void *args )
{
    const struct get_connection_info_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    const struct cipher_suite *suite = get_cipher_suite( s );
    SecPkgContext_ConnectionInfo *info = params->info;
    DWORD version;

    if (!suite) return SEC_E_INTERNAL_ERROR;

    info->dwProtocol = get_protocol( s, &version );
    info->aiCipher = suite->cipher;
    info->dwCipherStrength = suite->bits;
    info->aiHash = suite->hash;
    info->dwHashStrength = suite->hash_bits;
    switch (suite->kx)
    {
    case KX_RSA:   info->aiExch = CALG_RSA_KEYX; break;
    case KX_DHE:   info->aiExch = CALG_DH_EPHEM; break;
    case KX_ECDHE: info->aiExch = CALG_ECDH_EPHEM; break;
    }
    /* FIXME: info->dwExchStrength? */
    info->dwExchStrength = 0;
    return SEC_E_OK;
}

static void copy_ascii(WCHAR *dst, const char *src, unsigned int size)
{
    while (--size && *src) *dst++ = *src++;
    *dst = 0;
}

static NTSTATUS schan_get_cipher_info( void *args )
{
    static const char * const exchange_names[] = { "RSA", "DH", "ECDH" };
    const struct get_cipher_info_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    const struct cipher_suite *suite = get_cipher_suite( s );
    SecPkgContext_CipherInfo *info = params->info;

    if (!suite) return SEC_E_INTERNAL_ERROR;

    get_protocol( s, &info->dwProtocol );
    info->dwCipherSuite = suite->suite;
    info->dwBaseCipherSuite = suite->suite;
    copy_ascii( info->szCipherSuite, suite->name, ARRAY_SIZE(info->szCipherSuite) );
    copy_ascii( info->szCipher, suite->cipher_name, ARRAY_SIZE(info->szCipher) );
    info->dwCipherLen = suite->bits;
    info->dwCipherBlockLen = suite->block_size;
    copy_ascii( info->szHash, suite->hash_bits == 160 ? "SHA1" : suite->hash_name, ARRAY_SIZE(info->szHash) );
    info->dwHashLen = suite->hash_bits;
    copy_ascii( info->szExchange, exchange_names[suite->kx], ARRAY_SIZE(info->szExchange) );
    info->dwMinExchangeLen = 0;
    info->dwMaxExchangeLen = 65536;
    copy_ascii( info->szCertificate, suite->auth == AUTH_ECDSA ? "ECDSA" : "RSA", ARRAY_SIZE(info->szCertificate) );
    info->dwKeyType = 0; /* FIXME */
    return SEC_E_OK;
}

static NTSTATUS schan_get_unique_channel_binding( void *args )
{
    FIXME( "Secure Transport does not give the Finished message\n" );
    return SEC_E_UNSUPPORTED_FUNCTION;
}

static NTSTATUS schan_get_key_signature_algorithm( void *args )
{
    const struct session_params *params = args;
    const struct cipher_suite *suite = get_cipher_suite( session_from_handle( params->session ) );

    if (!suite) return 0;
    return suite->auth == AUTH_ECDSA ? CALG_ECDSA : CALG_RSA_SIGN;
}

/* The certificates in the order of the chain, the peer's own first. iOS gives them only through a trust object, which
 * orders them, leaves out what does not belong to the chain and adds the root when it knows it. */
static CFArrayRef get_peer_chain(struct mac_session *s)
{
    SecTrustRef trust = NULL;
    OSStatus status;

    if (s->peer_chain) return s->peer_chain;
    if ((status = SSLCopyPeerTrust( s->context, &trust )) || !trust)
    {
        WARN( "no certificate of the peer: %d\n", (int)status );
        return NULL;
    }
    SecTrustSetNetworkFetchAllowed( trust, false );
    s->peer_chain = SecTrustCopyCertificateChain( trust );
    CFRelease( trust );
    return s->peer_chain;
}

static NTSTATUS schan_get_session_peer_certificate( void *args )
{
    const struct get_session_peer_certificate_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    NTSTATUS status = SEC_E_INTERNAL_ERROR;
    CFArrayRef chain;
    CFIndex i, count;
    SIZE_T size;
    ULONG *sizes = (ULONG *)params->buffer;
    BYTE *ptr;

    unix_mutex_lock( &s->mutex );
    if (!(chain = get_peer_chain( s )) || !(count = CFArrayGetCount( chain ))) goto done;

    size = count * sizeof(*sizes);
    for (i = 0; i < count; i++)
    {
        CFDataRef data = SecCertificateCopyData( (SecCertificateRef)CFArrayGetValueAtIndex( chain, i ) );
        if (!data) goto done;
        size += CFDataGetLength( data );
        CFRelease( data );
    }

    if (!params->buffer || *params->bufsize < size)
    {
        *params->bufsize = size;
        status = SEC_E_BUFFER_TOO_SMALL;
        goto done;
    }

    ptr = params->buffer + count * sizeof(*sizes);
    for (i = 0; i < count; i++)
    {
        CFDataRef data = SecCertificateCopyData( (SecCertificateRef)CFArrayGetValueAtIndex( chain, i ) );
        if (!data) goto done;
        sizes[i] = CFDataGetLength( data );
        memcpy( ptr, CFDataGetBytePtr( data ), sizes[i] );
        ptr += sizes[i];
        CFRelease( data );
    }
    *params->bufsize = size;
    *params->retcount = count;
    status = SEC_E_OK;

done:
    unix_mutex_unlock( &s->mutex );
    return status;
}

static NTSTATUS schan_send( void *args )
{
    const struct send_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    NTSTATUS status = SEC_E_OK;
    SIZE_T total = 0;

    if (!params->length)
    {
        FIXME( "Secure Transport cannot send an empty record\n" );
        return SEC_E_INTERNAL_ERROR;
    }

    unix_mutex_lock( &s->mutex );
    init_schan_buffers( &s->out, params->output );
    flush_pending( s );

    while (total < params->length)
    {
        size_t sent = 0;
        OSStatus err = SSLWrite( s->context, (const char *)params->buffer + total, params->length - total, &sent );

        total += sent;
        if (err || !sent)
        {
            WARN( "SSLWrite failed: %d\n", (int)err );
            status = SEC_E_INTERNAL_ERROR;
            break;
        }
    }
    if (!status && s->pending_size) status = SEC_I_CONTINUE_NEEDED;

    *params->output_buffer_idx = s->out.current_buffer_idx;
    *params->output_offset = s->out.offset;
    init_schan_buffers( &s->out, NULL );
    unix_mutex_unlock( &s->mutex );
    return status;
}

static NTSTATUS schan_recv( void *args )
{
    const struct recv_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    NTSTATUS status = SEC_E_OK;
    SIZE_T received = 0;
    SSLSessionState state;
    OSStatus err = noErr;

    unix_mutex_lock( &s->mutex );
    init_schan_buffers( &s->in, params->input );
    s->in.limit = params->input_size;

    while (received < *params->length)
    {
        size_t count = 0;

        err = SSLRead( s->context, (char *)params->buffer + received, *params->length - received, &count );
        received += count;
        if (err || !count) break;
    }

    if (err && err != errSSLWouldBlock && err != errSSLClosedGraceful && err != errSSLPeerAuthCompleted)
    {
        WARN( "SSLRead failed: %d\n", (int)err );
        status = SEC_E_INTERNAL_ERROR;
    }
    /* The peer asked for a new handshake. Secure Transport has begun it, and its first message waits for the program's next
     * call of InitializeSecurityContext(). */
    else if (!SSLGetSessionState( s->context, &state ) && state == kSSLHandshake)
    {
        TRACE( "rehandshake requested\n" );
        if (s->peer_chain) CFRelease( s->peer_chain );
        s->peer_chain = NULL;
        status = SEC_I_RENEGOTIATE;
    }

    init_schan_buffers( &s->in, NULL );
    unix_mutex_unlock( &s->mutex );
    if (status == SEC_E_INTERNAL_ERROR) return status;
    *params->length = received;
    return status;
}

static CFMutableArrayRef parse_alpn_protocol_list(const unsigned char *buffer, unsigned int buflen)
{
    CFMutableArrayRef list = CFArrayCreateMutable( NULL, 0, &kCFTypeArrayCallBacks );

    while (list && buflen)
    {
        unsigned int len = *buffer++;
        CFStringRef protocol;

        buflen--;
        if (!len || len > buflen)
        {
            CFRelease( list );
            return NULL;
        }
        if ((protocol = CFStringCreateWithBytes( NULL, buffer, len, kCFStringEncodingASCII, false )))
        {
            CFArrayAppendValue( list, protocol );
            CFRelease( protocol );
        }
        else FIXME( "left out a protocol whose name is not ASCII\n" );
        buffer += len;
        buflen -= len;
    }
    return list;
}

static NTSTATUS schan_set_application_protocols( void *args )
{
    const struct set_application_protocols_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    unsigned int extension_len, extension, offset = 0;
    unsigned short list_len;
    CFMutableArrayRef protocols;
    OSStatus status;

    if (s->server)
    {
        FIXME( "Secure Transport does not read a client's application protocols\n" );
        return STATUS_NOT_SUPPORTED;
    }
    if (sizeof(extension_len) + sizeof(extension) + sizeof(list_len) > params->buflen) return STATUS_INVALID_PARAMETER;
    offset += sizeof(extension_len);
    memcpy( &extension, params->buffer + offset, sizeof(extension) );
    if (extension != SecApplicationProtocolNegotiationExt_ALPN)
    {
        FIXME( "extension %u not supported\n", extension );
        return STATUS_NOT_SUPPORTED;
    }
    offset += sizeof(extension);
    memcpy( &list_len, params->buffer + offset, sizeof(list_len) );
    offset += sizeof(list_len);
    if (list_len > params->buflen - offset) return STATUS_INVALID_PARAMETER;

    if (!(protocols = parse_alpn_protocol_list( params->buffer + offset, list_len ))) return STATUS_INVALID_PARAMETER;
    if (!CFArrayGetCount( protocols ))
    {
        CFRelease( protocols );
        return STATUS_INVALID_PARAMETER;
    }

    status = SSLSetALPNProtocols( s->context, protocols );
    CFRelease( protocols );
    if (status) WARN( "failed to set the application protocols: %d\n", (int)status );
    s->protocols = !status;
    return STATUS_SUCCESS;
}

static NTSTATUS schan_get_application_protocol( void *args )
{
    const struct get_application_protocol_params *params = args;
    struct mac_session *s = session_from_handle( params->session );
    SecPkgContext_ApplicationProtocol *protocol = params->protocol;
    CFStringRef selected = NULL;
    CFArrayRef answer = NULL;
    CFIndex size = 0;

    memset( protocol, 0, sizeof(*protocol) );
    if (!s->protocols) return SEC_E_OK;
    unix_mutex_lock( &s->mutex );
    if (!SSLCopyALPNProtocols( s->context, &answer ) && answer && CFArrayGetCount( answer ) == 1)
        selected = CFArrayGetValueAtIndex( answer, 0 );
    if (selected && CFStringGetBytes( selected, CFRangeMake( 0, CFStringGetLength( selected ) ), kCFStringEncodingASCII,
                                      0, false, protocol->ProtocolId, sizeof(protocol->ProtocolId), &size ) &&
        size)
    {
        protocol->ProtoNegoStatus = SecApplicationProtocolNegotiationStatus_Success;
        protocol->ProtoNegoExt    = SecApplicationProtocolNegotiationExt_ALPN;
        protocol->ProtocolIdSize  = size;
        TRACE( "returning %s\n", wine_dbgstr_an( (const char *)protocol->ProtocolId, size ) );
    }
    if (answer) CFRelease( answer );
    unix_mutex_unlock( &s->mutex );
    return SEC_E_OK;
}

static NTSTATUS schan_set_dtls_mtu( void *args )
{
    return SEC_E_UNSUPPORTED_FUNCTION;
}

static NTSTATUS schan_set_dtls_timeouts( void *args )
{
    return SEC_E_UNSUPPORTED_FUNCTION;
}

/* The size of a DER header for content of this size. */
static unsigned int der_header_size(unsigned int size)
{
    return size < 0x80 ? 2 : size < 0x100 ? 3 : size < 0x10000 ? 4 : 5;
}

static BYTE *der_put_header(BYTE *ptr, BYTE tag, unsigned int size)
{
    unsigned int len = der_header_size( size ) - 2;

    *ptr++ = tag;
    if (!len) *ptr++ = size;
    else
    {
        *ptr++ = 0x80 | len;
        while (len--) *ptr++ = size >> (8 * len);
    }
    return ptr;
}

struct der_integer
{
    const BYTE  *data;
    unsigned int size;
    BOOL         zero;  /* a leading zero keeps the number positive */
};

static struct der_integer der_integer(const BYTE *data, unsigned int size)
{
    struct der_integer ret = { data, size };

    while (ret.size > 1 && !*ret.data)
    {
        ret.data++;
        ret.size--;
    }
    ret.zero = ret.size && (*ret.data & 0x80);
    return ret;
}

/* BCRYPT_RSAKEY_BLOB, whose numbers are big-endian, to the RSAPrivateKey of PKCS #1. */
static CFDataRef get_pkcs1_key(ULONG key_size, const BYTE *key_blob)
{
    static const BYTE version = 0;
    const BCRYPT_RSAKEY_BLOB *hdr = (const BCRYPT_RSAKEY_BLOB *)key_blob;
    const BYTE *e, *n, *p, *q, *dp, *dq, *qi, *d;
    struct der_integer parts[9];
    unsigned int i, size = 0;
    CFMutableDataRef ret;
    UINT64 needed;
    BYTE *ptr;

    if (key_size < sizeof(*hdr)) return NULL;
    if (hdr->Magic != BCRYPT_RSAFULLPRIVATE_MAGIC)
    {
        FIXME( "unexpected magic %#x\n", (unsigned int)hdr->Magic );
        return NULL;
    }
    needed = sizeof(*hdr) + (UINT64)hdr->cbPublicExp + 2 * (UINT64)hdr->cbModulus + 3 * (UINT64)hdr->cbPrime1 +
             2 * (UINT64)hdr->cbPrime2;
    if (!hdr->cbPublicExp || !hdr->cbModulus || !hdr->cbPrime1 || !hdr->cbPrime2 || key_size < needed) return NULL;

    e  = (const BYTE *)(hdr + 1);
    n  = e + hdr->cbPublicExp;
    p  = n + hdr->cbModulus;
    q  = p + hdr->cbPrime1;
    dp = q + hdr->cbPrime2;
    dq = dp + hdr->cbPrime1;
    qi = dq + hdr->cbPrime2;
    d  = qi + hdr->cbPrime1;

    parts[0] = der_integer( &version, 1 );
    parts[1] = der_integer( n, hdr->cbModulus );
    parts[2] = der_integer( e, hdr->cbPublicExp );
    parts[3] = der_integer( d, hdr->cbModulus );
    parts[4] = der_integer( p, hdr->cbPrime1 );
    parts[5] = der_integer( q, hdr->cbPrime2 );
    parts[6] = der_integer( dp, hdr->cbPrime1 );
    parts[7] = der_integer( dq, hdr->cbPrime2 );
    parts[8] = der_integer( qi, hdr->cbPrime1 );

    for (i = 0; i < ARRAY_SIZE(parts); i++)
        size += der_header_size( parts[i].size + parts[i].zero ) + parts[i].size + parts[i].zero;

    if (!(ret = CFDataCreateMutable( NULL, 0 ))) return NULL;
    CFDataSetLength( ret, der_header_size( size ) + size );
    ptr = der_put_header( CFDataGetMutableBytePtr( ret ), 0x30, size );
    for (i = 0; i < ARRAY_SIZE(parts); i++)
    {
        ptr = der_put_header( ptr, 0x02, parts[i].size + parts[i].zero );
        if (parts[i].zero) *ptr++ = 0;
        memcpy( ptr, parts[i].data, parts[i].size );
        ptr += parts[i].size;
    }
    return ret;
}

static SecKeyRef get_private_key(ULONG key_size, const BYTE *key_blob)
{
    const void *names[] = { kSecAttrKeyType, kSecAttrKeyClass };
    const void *values[] = { kSecAttrKeyTypeRSA, kSecAttrKeyClassPrivate };
    CFErrorRef error = NULL;
    CFDictionaryRef attributes;
    CFDataRef data;
    SecKeyRef key = NULL;

    if (!(data = get_pkcs1_key( key_size, key_blob ))) return NULL;
    if ((attributes = CFDictionaryCreate( NULL, names, values, ARRAY_SIZE(names), &kCFTypeDictionaryKeyCallBacks,
                                          &kCFTypeDictionaryValueCallBacks )))
    {
        key = SecKeyCreateWithData( data, attributes, &error );
        CFRelease( attributes );
    }
    CFRelease( data );
    if (error)
    {
        WARN( "SecKeyCreateWithData failed: %ld\n", (long)CFErrorGetCode( error ) );
        CFRelease( error );
    }
    return key;
}

static void free_credentials(struct mac_credentials *creds)
{
    CFRelease( creds->certs );
    free( creds );
}

/* The credentials are 0 without a certificate. The key stays in memory: none of these calls touches a keychain. */
static NTSTATUS schan_allocate_certificate_credentials( void *args )
{
    const struct allocate_certificate_credentials_params *params = args;
    struct mac_credentials *creds;
    SecCertificateRef cert = NULL;
    SecIdentityRef identity = NULL;
    CFArrayRef certs = NULL;
    SecKeyRef key = NULL;
    CFDataRef data;

    params->c->credentials = 0;
    if (!params->cert_blob) return STATUS_SUCCESS;

    if (params->cert_encoding != X509_ASN_ENCODING)
    {
        FIXME( "encoding type %u not supported\n", (unsigned int)params->cert_encoding );
        return STATUS_INTERNAL_ERROR;
    }

    if ((data = CFDataCreate( NULL, params->cert_blob, params->cert_size )))
    {
        cert = SecCertificateCreateWithData( NULL, data );
        CFRelease( data );
    }
    if (cert) key = get_private_key( params->key_size, params->key_blob );
    if (key) identity = SecIdentityCreate( NULL, cert, key );
    if (identity) certs = CFArrayCreate( NULL, (const void **)&identity, 1, &kCFTypeArrayCallBacks );

    if (!certs) WARN( "no identity: certificate %p, key %p, identity %p\n", cert, key, identity );
    if (identity) CFRelease( identity );
    if (key) CFRelease( key );
    if (cert) CFRelease( cert );
    if (!certs) return STATUS_INTERNAL_ERROR;

    if (!(creds = malloc( sizeof(*creds) )))
    {
        CFRelease( certs );
        return STATUS_NO_MEMORY;
    }
    creds->certs = certs;
    add_to_process( &get_schannel_process()->credentials, &creds->entry );
    params->c->credentials = (ULONG_PTR)creds;
    return STATUS_SUCCESS;
}

static NTSTATUS schan_free_certificate_credentials( void *args )
{
    const struct free_certificate_credentials_params *params = args;
    struct mac_credentials *creds = credentials_from_handle( params->c->credentials );

    if (!creds) return STATUS_SUCCESS;
    remove_from_process( &creds->entry );
    free_credentials( creds );
    return STATUS_SUCCESS;
}

DECLSPEC_EXPORT int __wine_unix_process_init( struct unix_process *process )
{
    struct schannel_process *state;

    if (!(state = calloc( 1, sizeof(*state) ))) return STATUS_NO_MEMORY;
    pthread_mutex_init( &state->mutex, NULL );
    list_init( &state->sessions );
    list_init( &state->credentials );
    process->libs[UNIX_PROCESS_SECUR32] = state;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           __wine_unix_process_reap
 *
 * Nobody outside of the process sees a session, and no call here waits for anything, so all is left to
 * the time after the process's last thread.
 */
DECLSPEC_EXPORT int __wine_unix_process_reap( struct unix_process *process, enum unix_process_reap step )
{
    struct schannel_process *state = process->libs[UNIX_PROCESS_SECUR32];
    struct mac_credentials *creds, *next_creds;
    struct mac_session *session, *next_session;

    if (!state || step != UNIX_PROCESS_REAP_FREE) return 1;
    LIST_FOR_EACH_ENTRY_SAFE( session, next_session, &state->sessions, struct mac_session, entry )
        free_session( session );
    LIST_FOR_EACH_ENTRY_SAFE( creds, next_creds, &state->credentials, struct mac_credentials, entry )
        free_credentials( creds );
    process->libs[UNIX_PROCESS_SECUR32] = NULL;
    pthread_mutex_destroy( &state->mutex );
    free( state );
    return 1;
}

static NTSTATUS process_attach( void *args )
{
    return STATUS_SUCCESS;
}

static NTSTATUS process_detach( void *args )
{
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    process_attach,
    process_detach,
    schan_allocate_certificate_credentials,
    schan_create_session,
    schan_dispose_session,
    schan_free_certificate_credentials,
    schan_get_application_protocol,
    schan_get_cipher_info,
    schan_get_connection_info,
    schan_get_enabled_protocols,
    schan_get_key_signature_algorithm,
    schan_get_max_message_size,
    schan_get_session_cipher_block_size,
    schan_get_session_peer_certificate,
    schan_get_unique_channel_binding,
    schan_handshake,
    schan_recv,
    schan_send,
    schan_set_application_protocols,
    schan_set_dtls_mtu,
    schan_set_session_target,
    schan_set_dtls_timeouts,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count);

#ifdef _WIN64

typedef ULONG PTR32;

typedef struct SecBufferDesc32
{
    ULONG ulVersion;
    ULONG cBuffers;
    PTR32 pBuffers;
} SecBufferDesc32;

typedef struct SecBuffer32
{
    ULONG cbBuffer;
    ULONG BufferType;
    PTR32 pvBuffer;
} SecBuffer32;

static NTSTATUS wow64_schan_allocate_certificate_credentials( void *args )
{
    struct
    {
        PTR32 c;
        ULONG cert_encoding;
        ULONG cert_size;
        PTR32 cert_blob;
        ULONG key_size;
        PTR32 key_blob;
    } const *params32 = args;
    struct allocate_certificate_credentials_params params =
    {
        ULongToPtr(params32->c),
        params32->cert_encoding,
        params32->cert_size,
        ULongToPtr(params32->cert_blob),
        params32->key_size,
        ULongToPtr(params32->key_blob),
    };
    return schan_allocate_certificate_credentials(&params);
}

static NTSTATUS wow64_schan_create_session( void *args )
{
    struct
    {
        PTR32 cred;
        PTR32 session;
    } const *params32 = args;
    struct create_session_params params =
    {
        ULongToPtr(params32->cred),
        ULongToPtr(params32->session),
    };
    return schan_create_session(&params);
}

static NTSTATUS wow64_schan_free_certificate_credentials( void *args )
{
    struct
    {
        PTR32 c;
    } const *params32 = args;
    struct free_certificate_credentials_params params =
    {
        ULongToPtr(params32->c),
    };
    return schan_free_certificate_credentials(&params);
}

static NTSTATUS wow64_schan_get_application_protocol( void *args )
{
    struct
    {
        schan_session session;
        PTR32 protocol;
    } const *params32 = args;
    struct get_application_protocol_params params =
    {
        params32->session,
        ULongToPtr(params32->protocol),
    };
    return schan_get_application_protocol(&params);
}

static NTSTATUS wow64_schan_get_connection_info( void *args )
{
    struct
    {
        schan_session session;
        PTR32 info;
    } const *params32 = args;
    struct get_connection_info_params params =
    {
        params32->session,
        ULongToPtr(params32->info),
    };
    return schan_get_connection_info(&params);
}

static NTSTATUS wow64_schan_get_cipher_info( void *args )
{
    struct
    {
        schan_session session;
        PTR32 info;
    } const *params32 = args;
    struct get_cipher_info_params params =
    {
        params32->session,
        ULongToPtr(params32->info),
    };
    return schan_get_cipher_info(&params);
}

static NTSTATUS wow64_schan_get_session_peer_certificate( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        PTR32 bufsize;
        PTR32 retcount;
    } const *params32 = args;
    struct get_session_peer_certificate_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->bufsize),
        ULongToPtr(params32->retcount),
    };
    return schan_get_session_peer_certificate(&params);
}

static NTSTATUS wow64_schan_get_unique_channel_binding( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        PTR32 bufsize;
    } const *params32 = args;
    struct get_unique_channel_binding_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->bufsize),
    };
    return schan_get_unique_channel_binding(&params);
}

static void secbufferdesc_32to64(const SecBufferDesc32 *desc32, SecBufferDesc *desc)
{
    unsigned int i;

    desc->ulVersion = desc32->ulVersion;
    desc->cBuffers = desc32->cBuffers;
    for (i = 0; i < desc->cBuffers; ++i)
    {
        SecBuffer32 *buffer32 = ULongToPtr(desc32->pBuffers + i * sizeof(*buffer32));
        desc->pBuffers[i].cbBuffer = buffer32->cbBuffer;
        desc->pBuffers[i].BufferType = buffer32->BufferType;
        desc->pBuffers[i].pvBuffer = ULongToPtr(buffer32->pvBuffer);
    }
}

static NTSTATUS wow64_schan_handshake( void *args )
{
    SecBuffer input_buffers[3];
    SecBufferDesc input = { 0, 0, input_buffers };
    SecBuffer output_buffers[3];
    SecBufferDesc output = { 0, 0, output_buffers };

    struct
    {
        schan_session session;
        PTR32 input;
        ULONG input_size;
        PTR32 output;
        PTR32 input_offset;
        PTR32 output_buffer_idx;
        PTR32 output_offset;
        enum control_token control_token;
        unsigned int alert_type;
        unsigned int alert_number;
    } const *params32 = args;
    struct handshake_params params =
    {
        params32->session,
        params32->input ? &input : NULL,
        params32->input_size,
        params32->output ? &output : NULL,
        ULongToPtr(params32->input_offset),
        ULongToPtr(params32->output_buffer_idx),
        ULongToPtr(params32->output_offset),
        params32->control_token,
        params32->alert_type,
        params32->alert_number,
    };
    if (params32->input)
    {
        SecBufferDesc32 *desc32 = ULongToPtr(params32->input);
        assert(desc32->cBuffers <= ARRAY_SIZE(input_buffers));
        secbufferdesc_32to64(desc32, &input);
    }
    if (params32->output)
    {
        SecBufferDesc32 *desc32 = ULongToPtr(params32->output);
        assert(desc32->cBuffers <= ARRAY_SIZE(output_buffers));
        secbufferdesc_32to64(desc32, &output);
    }
    return schan_handshake(&params);
}

static NTSTATUS wow64_schan_recv( void *args )
{
    SecBuffer buffers[3];
    SecBufferDesc input = { 0, 0, buffers };

    struct
    {
        schan_session session;
        PTR32 input;
        ULONG input_size;
        PTR32 buffer;
        PTR32 length;
    } const *params32 = args;
    struct recv_params params =
    {
        params32->session,
        params32->input ? &input : NULL,
        params32->input_size,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->length),
    };
    if (params32->input)
    {
        SecBufferDesc32 *desc32 = ULongToPtr(params32->input);
        assert(desc32->cBuffers <= ARRAY_SIZE(buffers));
        secbufferdesc_32to64(desc32, &input);
    }
    return schan_recv(&params);
}

static NTSTATUS wow64_schan_send( void *args )
{
    SecBuffer buffers[3];
    SecBufferDesc output = { 0, 0, buffers };

    struct
    {
        schan_session session;
        PTR32 output;
        PTR32 buffer;
        ULONG length;
        PTR32 output_buffer_idx;
        PTR32 output_offset;
    } const *params32 = args;
    struct send_params params =
    {
        params32->session,
        params32->output ? &output : NULL,
        ULongToPtr(params32->buffer),
        params32->length,
        ULongToPtr(params32->output_buffer_idx),
        ULongToPtr(params32->output_offset),
    };
    if (params32->output)
    {
        SecBufferDesc32 *desc32 = ULongToPtr(params32->output);
        assert(desc32->cBuffers <= ARRAY_SIZE(buffers));
        secbufferdesc_32to64(desc32, &output);
    }
    return schan_send(&params);
}

static NTSTATUS wow64_schan_set_application_protocols( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        unsigned int buflen;
    } const *params32 = args;
    struct set_application_protocols_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        params32->buflen,
    };
    return schan_set_application_protocols(&params);
}

static NTSTATUS wow64_schan_set_session_target( void *args )
{
    struct
    {
        schan_session session;
        PTR32 target;
    } const *params32 = args;
    struct set_session_target_params params =
    {
        params32->session,
        ULongToPtr(params32->target),
    };
    return schan_set_session_target(&params);
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    process_attach,
    process_detach,
    wow64_schan_allocate_certificate_credentials,
    wow64_schan_create_session,
    schan_dispose_session,
    wow64_schan_free_certificate_credentials,
    wow64_schan_get_application_protocol,
    wow64_schan_get_cipher_info,
    wow64_schan_get_connection_info,
    schan_get_enabled_protocols,
    schan_get_key_signature_algorithm,
    schan_get_max_message_size,
    schan_get_session_cipher_block_size,
    wow64_schan_get_session_peer_certificate,
    wow64_schan_get_unique_channel_binding,
    wow64_schan_handshake,
    wow64_schan_recv,
    wow64_schan_send,
    wow64_schan_set_application_protocols,
    schan_set_dtls_mtu,
    wow64_schan_set_session_target,
    schan_set_dtls_timeouts,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count);

#endif /* _WIN64 */

#endif /* __APPLE__ && !SONAME_LIBGNUTLS */
