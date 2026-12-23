/*
 * Security.framework empty keychain HLE stubs.
 */
#include <stdint.h>

#include "objc.h"
#include "services.h"

enum { errSecItemNotFound = -25300 };

/* OSStatus SecItemAdd(CFDictionaryRef attributes, CFTypeRef *result) */
int hle_SecItemAdd(id attributes, void *result)
{
	(void)attributes;
	svc_clear_out(result, 1);
	svc_fail("Security", "SecItemAdd", errSecItemNotFound);
	return errSecItemNotFound;
}

/* OSStatus SecItemCopyMatching(CFDictionaryRef query, CFTypeRef *result) */
int hle_SecItemCopyMatching(id query, void *result)
{
	(void)query;
	svc_clear_out(result, 1);
	svc_fail("Security", "SecItemCopyMatching", errSecItemNotFound);
	return errSecItemNotFound;
}

/* OSStatus SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attributesToUpdate) */
int hle_SecItemUpdate(id query, id attributes)
{
	(void)query;
	(void)attributes;
	svc_fail("Security", "SecItemUpdate", errSecItemNotFound);
	return errSecItemNotFound;
}

/* OSStatus SecItemDelete(CFDictionaryRef query) */
int hle_SecItemDelete(id query)
{
	(void)query;
	svc_fail("Security", "SecItemDelete", errSecItemNotFound);
	return errSecItemNotFound;
}

uint32_t hle_kSecClass, hle_kSecClassGenericPassword, hle_kSecAttrAccount, hle_kSecAttrService, hle_kSecAttrLabel,
	hle_kSecReturnData, hle_kSecReturnAttributes, hle_kSecValueData;

void security_init(void)
{
	hle_kSecClass = nsstr_const("class");
	hle_kSecClassGenericPassword = nsstr_const("genp");
	hle_kSecAttrAccount = nsstr_const("acct");
	hle_kSecAttrService = nsstr_const("svce");
	hle_kSecAttrLabel = nsstr_const("labl");
	hle_kSecReturnData = nsstr_const("r_Data");
	hle_kSecReturnAttributes = nsstr_const("r_Attributes");
	hle_kSecValueData = nsstr_const("v_Data");
}
