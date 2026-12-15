# Paper Mario: The Thousand-Year Door (USA) policy, unchanged from the TTYD port
GAME_HLE = {'aramMgrToAram'}
PRE_HOOKS = {0x80199598: ("if(g_ws_patch)return;", None), 0x8000E3D4: ("if(g_ws_patch)goto L_8000e444;", 0x8000E444),
             0x801525f4: ("ttyd_aram_spin(c,4);hle_audio_pending(c);c->r[0]=LD16(c->r[30]);", None),
             0x8015263c: ("ttyd_aram_spin(c,0x10);hle_audio_pending(c);c->r[0]=LD16(c->r[30]);", None)}
ARQ_DEFER_CB = 0x8015286c

# TTYD was tuned for the original cooperative scheduler: no preemption at loop back-edges, retraces only in VIWaitForRetrace
LEGACY_SCHEDULER = True
