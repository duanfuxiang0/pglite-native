/*
 * Included by pg_locale.c only. In an embedded backend even temporary
 * setlocale() calls affect every other thread. Keep the six categories
 * PostgreSQL uses on the database thread. Helper processes retain the
 * regular PostgreSQL locale implementation.
 */
static locale_t native_locale;
static char native_locale_names[6][256];

bool
pglite_enter_locale(void)
{
	native_locale = newlocale(LC_ALL_MASK, "C", (locale_t) 0);
	if (!native_locale)
		return false;
	if (!uselocale(native_locale))
	{
		freelocale(native_locale);
		native_locale = (locale_t) 0;
		return false;
	}
	for (int i = 0; i < 6; ++i)
		strcpy(native_locale_names[i], "C");
	return true;
}

void
pglite_leave_locale(void)
{
	if (native_locale)
	{
		uselocale(LC_GLOBAL_LOCALE);
		freelocale(native_locale);
		native_locale = (locale_t) 0;
	}
}

static char *
pglite_setlocale(int category, const char *name)
{
	static const int categories[] = {LC_COLLATE, LC_CTYPE, LC_MESSAGES,
		LC_MONETARY, LC_NUMERIC, LC_TIME};
	static const int masks[] = {LC_COLLATE_MASK, LC_CTYPE_MASK, LC_MESSAGES_MASK,
		LC_MONETARY_MASK, LC_NUMERIC_MASK, LC_TIME_MASK};
	locale_t	copy;
	locale_t	next;
	int			i;

	if (!native_locale)
		return setlocale(category, name);
	for (i = 0; i < 6 && categories[i] != category; ++i)
		;
	if (i == 6)
		return NULL;
	if (!name)
		return native_locale_names[i];
	if (strlen(name) >= sizeof(native_locale_names[i]))
		return NULL;
	if (strcmp(name, native_locale_names[i]) == 0)
		return native_locale_names[i];

	/* newlocale may consume its base. Do not pass an active locale. */
	copy = duplocale(native_locale);
	if (!copy)
		return NULL;
	next = newlocale(masks[i], name, copy);
	if (!next)
	{
		freelocale(copy);
		return NULL;
	}
	if (!uselocale(next))
	{
		freelocale(next);
		return NULL;
	}
	freelocale(native_locale);
	native_locale = next;
	strcpy(native_locale_names[i], name);
	return native_locale_names[i];
}

#define setlocale(category, name) pglite_setlocale(category, name)
