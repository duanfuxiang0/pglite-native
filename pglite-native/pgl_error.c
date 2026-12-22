/*
 * pgl_error.c - embedded backend error recovery.
 *
 * This used to live in pgl_interactive_one.c together with a WASM-era
 * frontend wire loop that contained a fake MD5 authentication path.  The
 * loop was never wired into the native C API, but it was compiled into
 * libpglite.so and exported.  Keep only the genuinely used error cleanup
 * here; the protocol entrypoint will be reintroduced in the v2 engine work.
 */

/*
 * Reset the embedded backend after a caught ERROR so the next API call can
 * run on a clean command/transaction state.
 *
 * The caller must already be back in TopMemoryContext (PG_CATCH does this).
 */
void
clear_error(void)
{
    error_context_stack = NULL;
    HOLD_INTERRUPTS();

    disable_all_timeouts(false);	/* do first to avoid race condition */
    QueryCancelPending = false;
    idle_in_transaction_timeout_enabled = false;
    idle_session_timeout_enabled = false;
    DoingCommandRead = false;

    pq_comm_reset();
    EmitErrorReport();
    debug_query_string = NULL;

    AbortCurrentTransaction();

    if (am_walsender)
        WalSndErrorCleanup();

    PortalErrorCleanup();
    if (MyReplicationSlot != NULL)
        ReplicationSlotRelease();
#ifdef PG16
    ReplicationSlotCleanup();
#else
    ReplicationSlotCleanup(false);
#endif

    MemoryContextSwitchTo(TopMemoryContext);
    FlushErrorState();

    if (doing_extended_query_message)
        ignore_till_sync = true;

    xact_started = false;

    if (pq_is_reading_msg())
        ereport(FATAL,
                (errcode(ERRCODE_PROTOCOL_VIOLATION),
                 errmsg("terminating connection because protocol synchronization was lost")));

    RESUME_INTERRUPTS();

    /*
     * If we were handling an extended-query-protocol message, skip till next
     * Sync.  This also causes us not to issue ReadyForQuery (until we get
     * Sync).
     */
    if (!ignore_till_sync)
        send_ready_for_query = true;
}
