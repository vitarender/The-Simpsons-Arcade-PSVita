/*
 * StoreKit.framework offline HLE stubs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "foundation/runloop.h"
#include "objc.h"
#include "services.h"

#define SKErrorDomain "SKErrorDomain"
enum { SKErrorUnknown = 0, SKErrorPaymentNotAllowed = 4 };
enum { SKPaymentTransactionStateFailed = 2 };
#define STORE_DOWN "Cannot connect to iTunes Store"

#define NOTE(key, ...) svc_note("storekit", key, __VA_ARGS__)

/* a growable list of objects */
typedef struct { id *v; int n, cap; } id_list;

static void list_add(id_list *l, id o)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 8;
		l->v = realloc(l->v, l->cap * sizeof(*l->v));
	}
	l->v[l->n++] = o;
}

static int list_index(const id_list *l, id o)
{
	for (int i = 0; i < l->n; i++)
		if (l->v[i] == o)
			return i;
	return -1;
}

static void list_remove_at(id_list *l, int i)
{
	memmove(l->v + i, l->v + i + 1, (l->n - i - 1) * sizeof(*l->v));
	l->n--;
}

/* ---- SKPayment: an immutable product identifier (copied) and quantity 1 ---------- */

typedef struct { id product_id; int quantity; } payment_state;

static payment_state *PS(id p)
{
	static payment_state none = { 0, 1 };
	payment_state *st = objc_state(p);
	return st ? st : &none;
}

/* +1 payment of class cls */
static id new_payment(Class cls, id ident, int quantity)
{
	id p = objc_alloc(cls);
	payment_state *st = calloc(1, sizeof(*st));
	st->product_id = ident ? MSG(ident, S("copy")) : 0;   /* +1 */
	st->quantity = quantity;
	objc_set_state(p, st, free);
	return p;
}

id sk_m_payment_with_identifier(id cls, SEL _cmd, id ident)
{
	(void)_cmd;
	return objc_autorelease(new_payment(cls, ident, 1));
}

id sk_m_payment_with_product(id cls, SEL _cmd, id product)
{
	(void)_cmd;
	id ident = product && objc_responds(product, S("productIdentifier")) ? MSG(product, S("productIdentifier")) : 0;
	return objc_autorelease(new_payment(cls, ident, 1));
}

id sk_m_product_identifier(id self, SEL _cmd) { (void)_cmd; return PS(self)->product_id; }
int sk_m_quantity(id self, SEL _cmd) { (void)_cmd; return PS(self)->quantity; }
id sk_m_payment_copy(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_retain(self); }

id sk_m_payment_mutable_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return new_payment(CLS("SKMutablePayment"), PS(self)->product_id, PS(self)->quantity);
}

void sk_m_payment_dealloc(id self, SEL _cmd)
{
	payment_state *st = objc_state(self);
	if (st)
		objc_release(st->product_id);
	SUPER("SKPayment", self, _cmd);
}

id sk_m_mutable_payment_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return new_payment(CLS("SKPayment"), PS(self)->product_id, PS(self)->quantity);
}

static payment_state *payment_state_of(id p)
{
	payment_state *st = objc_state(p);
	if (!st) {
		st = calloc(1, sizeof(*st));
		st->quantity = 1;
		objc_set_state(p, st, free);
	}
	return st;
}

void sk_m_set_product_identifier(id self, SEL _cmd, id ident)
{
	(void)_cmd;
	payment_state *st = payment_state_of(self);
	id old = st->product_id;
	st->product_id = ident ? MSG(ident, S("copy")) : 0;
	objc_release(old);
}

void sk_m_set_quantity(id self, SEL _cmd, int n) { (void)_cmd; payment_state_of(self)->quantity = n; }

/* ---- SKPaymentTransaction (made only by the queue, always failed) ---------------- */

typedef struct { int state; id error, payment; } transaction_state;

static transaction_state *TS(id t)
{
	static transaction_state none = { SKPaymentTransactionStateFailed, 0, 0 };
	transaction_state *st = objc_state(t);
	return st ? st : &none;
}

int sk_m_tr_state(id self, SEL _cmd) { (void)_cmd; return TS(self)->state; }
id sk_m_tr_error(id self, SEL _cmd) { (void)_cmd; return TS(self)->error; }
id sk_m_tr_payment(id self, SEL _cmd) { (void)_cmd; return TS(self)->payment; }
id sk_m_tr_downloads(id self, SEL _cmd) { (void)self; (void)_cmd; return svc_array(NULL, 0); }

void sk_m_tr_dealloc(id self, SEL _cmd)
{
	transaction_state *st = objc_state(self);
	if (st) {
		objc_release(st->error);
		objc_release(st->payment);
	}
	SUPER("SKPaymentTransaction", self, _cmd);
}

/* ---- SKPaymentQueue ---------------------------------------------------------------- */

static id queue;               /* +defaultQueue, never released */
static id_list observers;      /* not retained, as on iOS */
static id_list pending;        /* failed transactions until finishTransaction: (the queue's references) */

enum { TELL_UPDATED, TELL_RESTORE_FAILED };

typedef struct {
	SEL sel;
	int kind;
	id transaction;    /* TELL_UPDATED: retained until the callout has run */
} tell_call;

/* the callout: sel to every observer that is still registered and implements
 * it, with an argument made for each */
static void tell_run(void *arg)
{
	tell_call *c = arg;
	int n = observers.n;
	id *snapshot = malloc((n + 1) * sizeof(*snapshot));
	memcpy(snapshot, observers.v, n * sizeof(*snapshot));
	for (int i = 0; i < n; i++) {
		id o = snapshot[i];
		if (list_index(&observers, o) < 0 || !objc_responds(o, c->sel))
			continue;
		id a = c->kind == TELL_UPDATED ? svc_array(&c->transaction, 1)
		                               : svc_error(SKErrorDomain, SKErrorUnknown, STORE_DOWN);
		MSG(o, c->sel, queue, a);
	}
	free(snapshot);
	objc_release(c->transaction);
	free(c);
}

static void tell(const char *sel, int kind, id transaction)
{
	tell_call *c = calloc(1, sizeof(*c));
	c->sel = sel_get(sel);
	c->kind = kind;
	c->transaction = objc_retain(transaction);
	rl_post(tell_run, c);
}

id sk_m_default_queue(id cls, SEL _cmd)
{
	(void)_cmd;
	if (!queue)
		queue = objc_alloc(cls);
	return queue;
}

signed char sk_m_can_make_payments(id cls, SEL _cmd)
{
	(void)cls;
	(void)_cmd;
	NOTE("can", "canMakePayments -> NO");
	return 0;
}

void sk_m_add_observer(id self, SEL _cmd, id o)
{
	(void)self;
	(void)_cmd;
	if (o && list_index(&observers, o) < 0)
		list_add(&observers, o);
}

void sk_m_remove_observer(id self, SEL _cmd, id o)
{
	(void)self;
	(void)_cmd;
	int i = list_index(&observers, o);
	if (i >= 0)
		list_remove_at(&observers, i);
}

id sk_m_transactions(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return svc_array(pending.v, pending.n);
}

/* the payment fails at once with SKErrorPaymentNotAllowed */
void sk_m_add_payment(id self, SEL _cmd, id payment)
{
	(void)self;
	(void)_cmd;
	id ident = payment && objc_responds(payment, S("productIdentifier")) ? MSG(payment, S("productIdentifier")) : 0;
	const char *name = nsstr_utf8(ident);
	char key[160];
	snprintf(key, sizeof(key), "pay:%s", name ? name : "null");
	NOTE(key, "addPayment: %s fails (purchases are disabled)", name ? name : "null");
	if (!payment)
		return;
	id t = objc_alloc(CLS("SKPaymentTransaction"));
	transaction_state *st = calloc(1, sizeof(*st));
	st->state = SKPaymentTransactionStateFailed;
	st->payment = MSG(payment, S("copy"));
	st->error = objc_retain(svc_error(SKErrorDomain, SKErrorPaymentNotAllowed, STORE_DOWN));
	objc_set_state(t, st, free);
	list_add(&pending, t);   /* the alloc's reference */
	tell("paymentQueue:updatedTransactions:", TELL_UPDATED, t);
}

void sk_m_finish_transaction(id self, SEL _cmd, id t)
{
	(void)self;
	(void)_cmd;
	int i = list_index(&pending, t);
	if (i >= 0) {
		list_remove_at(&pending, i);
		objc_release(t);
	}
}

static void restore_fails(void)
{
	NOTE("restore", "restoreCompletedTransactions fails (purchases are disabled)");
	tell("paymentQueue:restoreCompletedTransactionsFailedWithError:", TELL_RESTORE_FAILED, 0);
}

void sk_m_restore(id self, SEL _cmd) { (void)self; (void)_cmd; restore_fails(); }
void sk_m_restore_with_username(id self, SEL _cmd, id user) { (void)self; (void)_cmd; (void)user; restore_fails(); }

/* ---- SKRequest / SKProductsRequest / SKProductsResponse ------------------------------ */

typedef struct {
	id delegate;       /* assign */
	id ids;            /* retained (SKProductsRequest) */
	int started, cancelled;
} request_state;

static request_state *RS(id r)
{
	request_state *st = objc_state(r);
	if (!st) {
		st = calloc(1, sizeof(*st));
		objc_set_state(r, st, free);
	}
	return st;
}

id sk_m_request_delegate(id self, SEL _cmd) { (void)_cmd; return RS(self)->delegate; }
void sk_m_request_set_delegate(id self, SEL _cmd, id d) { (void)_cmd; RS(self)->delegate = d; }
void sk_m_request_cancel(id self, SEL _cmd) { (void)_cmd; RS(self)->cancelled = 1; }

id sk_m_products_request_init(id self, SEL _cmd, id ids)
{
	(void)_cmd;
	request_state *st = RS(self);
	id old = st->ids;
	st->delegate = 0;
	st->ids = objc_retain(ids);
	st->started = st->cancelled = 0;
	objc_release(old);
	return self;
}

typedef struct { id products, invalid; } response_state;

/* productsRequest:didReceiveResponse: (no products, every identifier
 * invalid), then requestDidFinish:, from a run loop callout */
static void products_answer(void *arg)
{
	id self = (id)(uintptr_t)arg;
	request_state *st = RS(self);
	id del = st->delegate;
	if (!st->cancelled && del) {
		if (objc_responds(del, S("productsRequest:didReceiveResponse:"))) {
			id r = objc_alloc(CLS("SKProductsResponse"));
			response_state *rs = calloc(1, sizeof(*rs));
			int n;
			id *items = svc_items(st->ids, &n);
			rs->products = objc_retain(svc_array(NULL, 0));
			rs->invalid = objc_retain(svc_array(items, n));
			free(items);
			objc_set_state(r, rs, free);
			MSG(del, S("productsRequest:didReceiveResponse:"), self, objc_autorelease(r));
		}
		if (!RS(self)->cancelled && objc_responds(del, S("requestDidFinish:")))
			MSG(del, S("requestDidFinish:"), self);
	}
	objc_release(self);
}

void sk_m_products_request_start(id self, SEL _cmd)
{
	(void)_cmd;
	request_state *st = RS(self);
	if (st->started)
		return;
	st->started = 1;
	char names[512] = "";
	int n;
	id *items = svc_items(st->ids, &n);
	for (int i = 0; i < n; i++) {
		const char *s = nsstr_utf8(items[i]);
		size_t len = strlen(names);
		snprintf(names + len, sizeof(names) - len, "%s%s", i ? "," : "", s ? s : "?");
	}
	free(items);
	char key[600];
	snprintf(key, sizeof(key), "products:%s", names);
	NOTE(key, "products request for %s: no products (the store is not available)", n ? names : "nothing");
	objc_retain(self);
	rl_post(products_answer, (void *)(uintptr_t)self);
}

void sk_m_products_request_dealloc(id self, SEL _cmd)
{
	request_state *st = objc_state(self);
	if (st)
		objc_release(st->ids);
	SUPER("SKProductsRequest", self, _cmd);
}

static response_state *RP(id r)
{
	static response_state none;
	response_state *st = objc_state(r);
	return st ? st : &none;
}

id sk_m_response_products(id self, SEL _cmd) { (void)_cmd; return RP(self)->products; }
id sk_m_response_invalid(id self, SEL _cmd) { (void)_cmd; return RP(self)->invalid; }

void sk_m_response_dealloc(id self, SEL _cmd)
{
	response_state *st = objc_state(self);
	if (st) {
		objc_release(st->products);
		objc_release(st->invalid);
	}
	SUPER("SKProductsResponse", self, _cmd);
}
