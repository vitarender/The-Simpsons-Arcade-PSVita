/*
 * AddressBook.framework offline HLE stubs.
 */
#include <stdint.h>

#include "objc.h"
#include "services.h"

enum { kABRecordInvalidID = -1 };

#define FAIL(name, value) svc_fail("AddressBook", name, value)

/* ---- address books ------------------------------------------------------------ */

id hle_ABAddressBookCreate(void)
{
	FAIL("ABAddressBookCreate", 0);
	return 0;
}

/* ABAddressBookRef ABAddressBookCreateWithOptions(CFDictionaryRef options, CFErrorRef *error) */
id hle_ABAddressBookCreateWithOptions(id options, void *error)
{
	(void)options;
	svc_clear_out(error, 1);
	FAIL("ABAddressBookCreateWithOptions", 0);
	return 0;
}

/* void ABAddressBookRequestAccessWithCompletion(ABAddressBookRef, void (^)(bool granted, CFErrorRef error)) */
void hle_ABAddressBookRequestAccessWithCompletion(id book, id completion)
{
	(void)book;
	svc_note("AddressBook", "access", "access request answered with granted = false");
	if (completion)
		BLOCK_CALL(completion, 0, 0);
}

/* bool ABAddressBookAddRecord(ABAddressBookRef, ABRecordRef, CFErrorRef *error) */
signed char hle_ABAddressBookAddRecord(id book, id record, void *error)
{
	(void)book;
	(void)record;
	svc_clear_out(error, 1);
	FAIL("ABAddressBookAddRecord", 0);
	return 0;
}

signed char hle_ABAddressBookRemoveRecord(id book, id record, void *error)
{
	(void)book;
	(void)record;
	svc_clear_out(error, 1);
	FAIL("ABAddressBookRemoveRecord", 0);
	return 0;
}

signed char hle_ABAddressBookSave(id book, void *error)
{
	(void)book;
	svc_clear_out(error, 1);
	FAIL("ABAddressBookSave", 0);
	return 0;
}

void hle_ABAddressBookRevert(id book)
{
	(void)book;
	FAIL("ABAddressBookRevert", 0);
}

id hle_ABAddressBookCopyArrayOfAllGroups(id book)
{
	(void)book;
	FAIL("ABAddressBookCopyArrayOfAllGroups", 0);
	return 0;
}

id hle_ABAddressBookCopyArrayOfAllPeople(id book)
{
	(void)book;
	FAIL("ABAddressBookCopyArrayOfAllPeople", 0);
	return 0;
}

id hle_ABAddressBookGetGroupWithRecordID(id book, int record_id)
{
	(void)book;
	(void)record_id;
	FAIL("ABAddressBookGetGroupWithRecordID", 0);
	return 0;
}

int hle_ABAddressBookGetPersonCount(id book)
{
	(void)book;
	FAIL("ABAddressBookGetPersonCount", 0);
	return 0;
}

id hle_ABAddressBookGetPersonWithRecordID(id book, int record_id)
{
	(void)book;
	(void)record_id;
	FAIL("ABAddressBookGetPersonWithRecordID", 0);
	return 0;
}

/* void ABAddressBookRegisterExternalChangeCallback(ABAddressBookRef, ABExternalChangeCallback, void *context) */
void hle_ABAddressBookRegisterExternalChangeCallback(id book, void *callback, void *context)
{
	(void)book;
	(void)callback;
	(void)context;
	FAIL("ABAddressBookRegisterExternalChangeCallback", 0);
}

void hle_ABAddressBookUnregisterExternalChangeCallback(id book, void *callback, void *context)
{
	(void)book;
	(void)callback;
	(void)context;
	FAIL("ABAddressBookUnregisterExternalChangeCallback", 0);
}

/* ---- groups ---------------------------------------------------------------------- */

id hle_ABGroupCreate(void)
{
	FAIL("ABGroupCreate", 0);
	return 0;
}

/* bool ABGroupAddMember(ABRecordRef group, ABRecordRef person, CFErrorRef *error) */
signed char hle_ABGroupAddMember(id group, id person, void *error)
{
	(void)group;
	(void)person;
	svc_clear_out(error, 1);
	FAIL("ABGroupAddMember", 0);
	return 0;
}

signed char hle_ABGroupRemoveMember(id group, id member, void *error)
{
	(void)group;
	(void)member;
	svc_clear_out(error, 1);
	FAIL("ABGroupRemoveMember", 0);
	return 0;
}

id hle_ABGroupCopyArrayOfAllMembers(id group)
{
	(void)group;
	FAIL("ABGroupCopyArrayOfAllMembers", 0);
	return 0;
}

/* CFArrayRef ABGroupCopyArrayOfAllMembersWithSortOrdering(ABRecordRef group, ABPersonSortOrdering) */
id hle_ABGroupCopyArrayOfAllMembersWithSortOrdering(id group, unsigned int ordering)
{
	(void)group;
	(void)ordering;
	FAIL("ABGroupCopyArrayOfAllMembersWithSortOrdering", 0);
	return 0;
}

/* ---- multi-values ------------------------------------------------------------------ */

/* ABMutableMultiValueRef ABMultiValueCreateMutable(ABPropertyType) */
id hle_ABMultiValueCreateMutable(unsigned int type)
{
	(void)type;
	FAIL("ABMultiValueCreateMutable", 0);
	return 0;
}

/* bool ABMultiValueAddValueAndLabel(ABMutableMultiValueRef, CFTypeRef value, CFStringRef label,
 *                                   ABMultiValueIdentifier *outIdentifier) */
signed char hle_ABMultiValueAddValueAndLabel(id multi, id value, id label, void *out_identifier)
{
	(void)multi;
	(void)value;
	(void)label;
	svc_clear_out(out_identifier, 1);
	FAIL("ABMultiValueAddValueAndLabel", 0);
	return 0;
}

id hle_ABMultiValueCopyArrayOfAllValues(id multi)
{
	(void)multi;
	FAIL("ABMultiValueCopyArrayOfAllValues", 0);
	return 0;
}

id hle_ABMultiValueCopyLabelAtIndex(id multi, int index)
{
	(void)multi;
	(void)index;
	FAIL("ABMultiValueCopyLabelAtIndex", 0);
	return 0;
}

id hle_ABMultiValueCopyValueAtIndex(id multi, int index)
{
	(void)multi;
	(void)index;
	FAIL("ABMultiValueCopyValueAtIndex", 0);
	return 0;
}

int hle_ABMultiValueGetCount(id multi)
{
	(void)multi;
	FAIL("ABMultiValueGetCount", 0);
	return 0;
}

/* ---- people and records ------------------------------------------------------------- */

id hle_ABPersonCreate(void)
{
	FAIL("ABPersonCreate", 0);
	return 0;
}

id hle_ABPersonCopyImageData(id person)
{
	(void)person;
	FAIL("ABPersonCopyImageData", 0);
	return 0;
}

/* CFStringRef ABPersonCopyLocalizedPropertyName(ABPropertyID) */
id hle_ABPersonCopyLocalizedPropertyName(int property)
{
	(void)property;
	FAIL("ABPersonCopyLocalizedPropertyName", 0);
	return 0;
}

unsigned int hle_ABPersonGetCompositeNameFormat(void)
{
	FAIL("ABPersonGetCompositeNameFormat", 0);
	return 0;
}

unsigned int hle_ABPersonGetTypeOfProperty(int property)
{
	(void)property;
	FAIL("ABPersonGetTypeOfProperty", 0);
	return 0;
}

signed char hle_ABPersonHasImageData(id person)
{
	(void)person;
	FAIL("ABPersonHasImageData", 0);
	return 0;
}

/* bool ABPersonRemoveImageData(ABRecordRef person, CFErrorRef *error) */
signed char hle_ABPersonRemoveImageData(id person, void *error)
{
	(void)person;
	svc_clear_out(error, 1);
	FAIL("ABPersonRemoveImageData", 0);
	return 0;
}

/* bool ABPersonSetImageData(ABRecordRef person, CFDataRef imageData, CFErrorRef *error) */
signed char hle_ABPersonSetImageData(id person, id data, void *error)
{
	(void)person;
	(void)data;
	svc_clear_out(error, 1);
	FAIL("ABPersonSetImageData", 0);
	return 0;
}

id hle_ABRecordCopyCompositeName(id record)
{
	(void)record;
	FAIL("ABRecordCopyCompositeName", 0);
	return 0;
}

/* CFTypeRef ABRecordCopyValue(ABRecordRef, ABPropertyID) */
id hle_ABRecordCopyValue(id record, int property)
{
	(void)record;
	(void)property;
	FAIL("ABRecordCopyValue", 0);
	return 0;
}

int hle_ABRecordGetRecordID(id record)
{
	(void)record;
	FAIL("ABRecordGetRecordID", kABRecordInvalidID);
	return kABRecordInvalidID;
}

unsigned int hle_ABRecordGetRecordType(id record)
{
	(void)record;
	FAIL("ABRecordGetRecordType", 0);
	return 0;
}

/* bool ABRecordSetValue(ABRecordRef, ABPropertyID, CFTypeRef value, CFErrorRef *error) */
signed char hle_ABRecordSetValue(id record, int property, id value, void *error)
{
	(void)record;
	(void)property;
	(void)value;
	svc_clear_out(error, 1);
	FAIL("ABRecordSetValue", 0);
	return 0;
}

/* ---- constants ------------------------------------------------------------------------ */

uint32_t hle_kABPersonAddressStreetKey, hle_kABPersonAddressCityKey, hle_kABPersonAddressStateKey,
	hle_kABPersonAddressZIPKey, hle_kABPersonAddressCountryKey, hle_kABPersonAddressCountryCodeKey,
	hle_kABPersonInstantMessageServiceKey, hle_kABPersonInstantMessageUsernameKey, hle_kABPersonPhoneMobileLabel,
	hle_kABPersonPhoneIPhoneLabel;

void addressbook_init(void)
{
	hle_kABPersonAddressStreetKey = nsstr_const("Street");
	hle_kABPersonAddressCityKey = nsstr_const("City");
	hle_kABPersonAddressStateKey = nsstr_const("State");
	hle_kABPersonAddressZIPKey = nsstr_const("ZIP");
	hle_kABPersonAddressCountryKey = nsstr_const("Country");
	hle_kABPersonAddressCountryCodeKey = nsstr_const("CountryCode");
	hle_kABPersonInstantMessageServiceKey = nsstr_const("service");
	hle_kABPersonInstantMessageUsernameKey = nsstr_const("username");
	hle_kABPersonPhoneMobileLabel = nsstr_const("_$!<Mobile>!$_");
	hle_kABPersonPhoneIPhoneLabel = nsstr_const("iPhone");
}
