/*
 * CFNetwork.framework offline HLE stubs.
 */
#include <stdint.h>

#include "objc.h"
#include "services.h"

#define FAIL(name, value) svc_fail("CFNetwork", name, value)

/* ---- functions ----------------------------------------------------------------- */

id hle_CFHTTPAuthenticationCopyMethod(id auth)
{
	(void)auth;
	FAIL("CFHTTPAuthenticationCopyMethod", 0);
	return 0;
}

id hle_CFHTTPAuthenticationCopyRealm(id auth)
{
	(void)auth;
	FAIL("CFHTTPAuthenticationCopyRealm", 0);
	return 0;
}

/* CFHTTPAuthenticationRef CFHTTPAuthenticationCreateFromResponse(CFAllocatorRef, CFHTTPMessageRef response) */
id hle_CFHTTPAuthenticationCreateFromResponse(void *alloc, id response)
{
	(void)alloc;
	(void)response;
	FAIL("CFHTTPAuthenticationCreateFromResponse", 0);
	return 0;
}

/* Boolean CFHTTPAuthenticationIsValid(CFHTTPAuthenticationRef, CFStreamError *error) */
unsigned char hle_CFHTTPAuthenticationIsValid(id auth, void *error)
{
	(void)auth;
	svc_clear_out(error, 2);
	FAIL("CFHTTPAuthenticationIsValid", 0);
	return 0;
}

unsigned char hle_CFHTTPAuthenticationRequiresAccountDomain(id auth)
{
	(void)auth;
	FAIL("CFHTTPAuthenticationRequiresAccountDomain", 0);
	return 0;
}

unsigned char hle_CFHTTPAuthenticationRequiresUserNameAndPassword(id auth)
{
	(void)auth;
	FAIL("CFHTTPAuthenticationRequiresUserNameAndPassword", 0);
	return 0;
}

/* Boolean CFHTTPMessageApplyCredentialDictionary(CFHTTPMessageRef, CFHTTPAuthenticationRef,
 *                                                CFDictionaryRef, CFStreamError *error) */
unsigned char hle_CFHTTPMessageApplyCredentialDictionary(id request, id auth, id dict, void *error)
{
	(void)request;
	(void)auth;
	(void)dict;
	svc_clear_out(error, 2);
	FAIL("CFHTTPMessageApplyCredentialDictionary", 0);
	return 0;
}

id hle_CFHTTPMessageCopyAllHeaderFields(id message)
{
	(void)message;
	FAIL("CFHTTPMessageCopyAllHeaderFields", 0);
	return 0;
}

id hle_CFHTTPMessageCopyResponseStatusLine(id response)
{
	(void)response;
	FAIL("CFHTTPMessageCopyResponseStatusLine", 0);
	return 0;
}

id hle_CFHTTPMessageCopyVersion(id message)
{
	(void)message;
	FAIL("CFHTTPMessageCopyVersion", 0);
	return 0;
}

/* CFHTTPMessageRef CFHTTPMessageCreateRequest(CFAllocatorRef, CFStringRef method, CFURLRef, CFStringRef version) */
id hle_CFHTTPMessageCreateRequest(void *alloc, id method, id url, id version)
{
	(void)alloc;
	(void)method;
	(void)url;
	(void)version;
	FAIL("CFHTTPMessageCreateRequest", 0);
	return 0;
}

int hle_CFHTTPMessageGetResponseStatusCode(id response)
{
	(void)response;
	FAIL("CFHTTPMessageGetResponseStatusCode", 0);
	return 0;
}

unsigned char hle_CFHTTPMessageIsHeaderComplete(id message)
{
	(void)message;
	FAIL("CFHTTPMessageIsHeaderComplete", 0);
	return 0;
}

void hle_CFHTTPMessageSetHeaderFieldValue(id message, id field, id value)
{
	(void)message;
	(void)field;
	(void)value;
	FAIL("CFHTTPMessageSetHeaderFieldValue", 0);
}

/* CFArrayRef CFNetworkCopyProxiesForAutoConfigurationScript(CFStringRef script, CFURLRef, CFErrorRef *error) */
id hle_CFNetworkCopyProxiesForAutoConfigurationScript(id script, id url, void *error)
{
	(void)script;
	(void)url;
	svc_clear_out(error, 1);
	FAIL("CFNetworkCopyProxiesForAutoConfigurationScript", 0);
	return 0;
}

id hle_CFNetworkCopyProxiesForURL(id url, id settings)
{
	(void)url;
	(void)settings;
	FAIL("CFNetworkCopyProxiesForURL", 0);
	return 0;
}

id hle_CFNetworkCopySystemProxySettings(void)
{
	FAIL("CFNetworkCopySystemProxySettings", 0);
	return 0;
}

/* CFReadStreamRef CFReadStreamCreateForHTTPRequest(CFAllocatorRef, CFHTTPMessageRef request) */
id hle_CFReadStreamCreateForHTTPRequest(void *alloc, id request)
{
	(void)alloc;
	(void)request;
	FAIL("CFReadStreamCreateForHTTPRequest", 0);
	return 0;
}

/* CFReadStreamRef CFReadStreamCreateForStreamedHTTPRequest(CFAllocatorRef, CFHTTPMessageRef, CFReadStreamRef body) */
id hle_CFReadStreamCreateForStreamedHTTPRequest(void *alloc, id headers, id body)
{
	(void)alloc;
	(void)headers;
	(void)body;
	FAIL("CFReadStreamCreateForStreamedHTTPRequest", 0);
	return 0;
}

/* ---- constants ------------------------------------------------------------------ */

uint32_t hle_kCFErrorDomainCFNetwork, hle_kCFHTTPAuthenticationAccountDomain, hle_kCFHTTPAuthenticationPassword,
	hle_kCFHTTPAuthenticationSchemeBasic, hle_kCFHTTPAuthenticationSchemeNTLM, hle_kCFHTTPAuthenticationUsername,
	hle_kCFHTTPVersion1_0, hle_kCFHTTPVersion1_1, hle_kCFProxyAutoConfigurationURLKey, hle_kCFProxyHostNameKey,
	hle_kCFProxyPortNumberKey, hle_kCFProxyTypeHTTP, hle_kCFProxyTypeKey, hle_kCFProxyTypeSOCKS,
	hle_kCFStreamPropertyHTTPAttemptPersistentConnection, hle_kCFStreamPropertyHTTPProxy,
	hle_kCFStreamPropertyHTTPProxyHost, hle_kCFStreamPropertyHTTPProxyPort,
	hle_kCFStreamPropertyHTTPRequestBytesWrittenCount, hle_kCFStreamPropertyHTTPResponseHeader,
	hle_kCFStreamPropertyHTTPSProxyHost, hle_kCFStreamPropertyHTTPSProxyPort,
	hle_kCFStreamPropertyHTTPShouldAutoredirect, hle_kCFStreamPropertySSLSettings, hle_kCFStreamSSLAllowsAnyRoot,
	hle_kCFStreamSSLAllowsExpiredCertificates, hle_kCFStreamSSLAllowsExpiredRoots, hle_kCFStreamSSLLevel,
	hle_kCFStreamSSLPeerName, hle_kCFStreamSSLValidatesCertificateChain;

void cfnetwork_init(void)
{
	static const struct { uint32_t *cell; const char *value; } keys[] = {
		{ &hle_kCFErrorDomainCFNetwork, "kCFErrorDomainCFNetwork" },
		{ &hle_kCFHTTPAuthenticationAccountDomain, "kCFHTTPAuthenticationAccountDomain" },
		{ &hle_kCFHTTPAuthenticationPassword, "kCFHTTPAuthenticationPassword" },
		{ &hle_kCFHTTPAuthenticationSchemeBasic, "Basic" },
		{ &hle_kCFHTTPAuthenticationSchemeNTLM, "NTLM" },
		{ &hle_kCFHTTPAuthenticationUsername, "kCFHTTPAuthenticationUsername" },
		{ &hle_kCFHTTPVersion1_0, "HTTP/1.0" },
		{ &hle_kCFHTTPVersion1_1, "HTTP/1.1" },
		{ &hle_kCFProxyAutoConfigurationURLKey, "kCFProxyAutoConfigurationURLKey" },
		{ &hle_kCFProxyHostNameKey, "kCFProxyHostNameKey" },
		{ &hle_kCFProxyPortNumberKey, "kCFProxyPortNumberKey" },
		{ &hle_kCFProxyTypeHTTP, "kCFProxyTypeHTTP" },
		{ &hle_kCFProxyTypeKey, "kCFProxyTypeKey" },
		{ &hle_kCFProxyTypeSOCKS, "kCFProxyTypeSOCKS" },
		{ &hle_kCFStreamPropertyHTTPAttemptPersistentConnection, "kCFStreamPropertyHTTPAttemptPersistentConnection" },
		{ &hle_kCFStreamPropertyHTTPProxy, "kCFStreamPropertyHTTPProxy" },
		{ &hle_kCFStreamPropertyHTTPProxyHost, "HTTPProxy" },
		{ &hle_kCFStreamPropertyHTTPProxyPort, "HTTPPort" },
		{ &hle_kCFStreamPropertyHTTPRequestBytesWrittenCount, "kCFStreamPropertyHTTPRequestBytesWrittenCount" },
		{ &hle_kCFStreamPropertyHTTPResponseHeader, "kCFStreamPropertyHTTPResponseHeader" },
		{ &hle_kCFStreamPropertyHTTPSProxyHost, "HTTPSProxy" },
		{ &hle_kCFStreamPropertyHTTPSProxyPort, "HTTPSPort" },
		{ &hle_kCFStreamPropertyHTTPShouldAutoredirect, "kCFStreamPropertyHTTPShouldAutoredirect" },
		{ &hle_kCFStreamPropertySSLSettings, "kCFStreamPropertySSLSettings" },
		{ &hle_kCFStreamSSLAllowsAnyRoot, "kCFStreamSSLAllowsAnyRoot" },
		{ &hle_kCFStreamSSLAllowsExpiredCertificates, "kCFStreamSSLAllowsExpiredCertificates" },
		{ &hle_kCFStreamSSLAllowsExpiredRoots, "kCFStreamSSLAllowsExpiredRoots" },
		{ &hle_kCFStreamSSLLevel, "kCFStreamSSLLevel" },
		{ &hle_kCFStreamSSLPeerName, "kCFStreamSSLPeerName" },
		{ &hle_kCFStreamSSLValidatesCertificateChain, "kCFStreamSSLValidatesCertificateChain" },
	};
	for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		*keys[i].cell = nsstr_const(keys[i].value);
}
