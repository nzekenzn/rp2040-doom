//
// Copyright(C) 1993-1996 Id Software, Inc.
// Copyright(C) 2005-2014 Simon Howard
// Copyright(C) 2021-2022 Graham Sanderson
//
// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License
// as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// DESCRIPTION:
//	DOOM main program (D_DoomMain) and game loop (D_DoomLoop),
//	plus functions to determine game mode (shareware, registered),
//	parse command line parameters, configure game parameters (turbo),
//	and call the startup functions.
//


#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "deh_main.h"
#include "doomdef.h"
#include "doomstat.h"

#include "dstrings.h"
#include "sounds.h"

#include "d_iwad.h"

#include "z_zone.h"
#include "w_main.h"
#include "w_wad.h"
#include "s_sound.h"
#include "v_diskicon.h"
#include "v_video.h"

#include "f_finale.h"
#include "f_wipe.h"

#include "m_argv.h"
#include "m_config.h"
#include "m_controls.h"
#include "m_misc.h"
#include "m_menu.h"
#include "p_saveg.h"

#include "i_endoom.h"
#include "i_input.h"
#include "i_joystick.h"
#include "i_system.h"
#include "i_timer.h"
#include "i_video.h"

#include "g_game.h"

#include "hu_stuff.h"
#include "wi_stuff.h"
#include "st_stuff.h"
#include "am_map.h"
#include "net_client.h"
#include "net_dedicated.h"
#include "net_query.h"

#include "p_setup.h"
#include "r_local.h"
#include "statdump.h"

#if PICO_DOOM
#include "picodoom.h"
#endif

#include "d_main.h"
#if PICO_BUILD
#include "i_picosound.h"
#if USB_SUPPORT
#include "tusb.h"
#endif
#endif

void D_DoomLoop (void);

#if !NO_FILE_ACCESS
char *          savegamedir;
char *          iwadfile;
#endif

boolean		devparm;
boolean         nomonsters;
boolean         respawnparm;
boolean         fastparm;

skill_t		startskill;
isb_int8_t      startepisode;
isb_int8_t	startmap;
boolean		autostart;
isb_int8_t      startloadgame;

boolean		advancedemo;
boolean         storedemo;
boolean         main_loop_started = false;

#if !USE_MEMMAP_ONLY
char		wadfile[1024];
#endif
char		mapdir[1024];

isb_int8_t      show_endoom = 1;
#if !DOOM_TINY
int             show_diskicon = 1;
#else
#define show_diskicon 0
#endif

void D_ConnectNetGame(void);
void D_CheckNetGame(void);

void D_ProcessEvents (void)
{
    event_t*	ev;

    if (storedemo)
        return;

    while ((ev = D_PopEvent()) != NULL)
    {
	if (M_Responder (ev))
	    continue;
	G_Responder (ev);
    }
}

gamestate_t     wipegamestate = GS_DEMOSCREEN;
extern  boolean setsizeneeded;
extern  isb_int8_t showMessages;
void R_ExecuteSetViewSize (void);

boolean D_Display (void)
{
    static uint8_t dd_dbg = 0;
    boolean dd_trace = (dd_dbg < 3);
    if (dd_trace) {
        printf("DBG: dd start\n");
        fflush(stdout);
    }
#if PICO_DOOM
    pd_begin_frame();
    if (dd_trace) {
        printf("DBG: dd after pd_begin_frame\n");
        fflush(stdout);
    }
#endif

#if !DOOM_TINY
    static  boolean		viewactivestate = false;
    static  boolean		menuactivestate = false;
    static  boolean		inhelpscreensstate = false;
    static  boolean		fullscreen = false;
#endif
    static  gamestate_t		oldgamestate = -1;
    boolean			wipe;
#if !DOOM_TINY
    static  int			borderdrawcount;
    boolean			redrawsbar;

    redrawsbar = false;

    if (setsizeneeded)
    {
	R_ExecuteSetViewSize ();
	oldgamestate = -1;
	borderdrawcount = 3;
    }
#endif

    if (gamestate != wipegamestate)
    {
	wipe = true;
#if !DOOM_TINY
	wipe_StartScreen(0, 0, SCREENWIDTH, SCREENHEIGHT);
#endif
    }
    else
	wipe = false;

#if DOOM_TINY
    if (!wipestate || wipestate == WIPESTATE_REDRAW1) {
#endif
    if (gamestate == GS_LEVEL && gametic)
	HU_Erase();

#if !PD_COLUMNS
    switch (gamestate)
    {
      case GS_LEVEL:
	if (!gametic)
	    break;
	if (automapactive)
	    AM_Drawer ();
	if (wipe || (viewheight != SCREENHEIGHT && fullscreen))
	    redrawsbar = true;
	if (inhelpscreensstate && !inhelpscreens)
	    redrawsbar = true;
	ST_Drawer (viewheight == SCREENHEIGHT, redrawsbar );
	fullscreen = viewheight == SCREENHEIGHT;
	break;

      case GS_INTERMISSION:
#if !NO_USE_WI
	WI_Drawer ();
#endif
	break;

      case GS_FINALE:
	F_Drawer ();
	break;

      case GS_DEMOSCREEN:
	D_PageDrawer ();
	break;
    }
#endif

    I_UpdateNoBlit ();

#if !DOOM_TINY
    if (gamestate == GS_LEVEL && !automapactive && gametic)
#else
    if (gamestate == GS_LEVEL && !automapactive)
#endif
	    R_RenderPlayerView (&players[displayplayer]);

    if (dd_trace) {
        printf("DBG: dd after view\n");
        fflush(stdout);
    }

#if !DOOM_TINY
    if (gamestate == GS_LEVEL && gametic)
	HU_Drawer ();
#endif

    if (gamestate != oldgamestate && gamestate != GS_LEVEL) {
#if !USE_WHD
        I_SetPalette (W_CacheLumpName (DEH_String("PLAYPAL"),PU_CACHE));
#else
        I_SetPaletteNum(0);
#endif
    }

    if (gamestate == GS_LEVEL && oldgamestate != GS_LEVEL)
    {
#if !DOOM_TINY
	viewactivestate = false;
#endif
#if !NO_RDRAW
	R_FillBackScreen ();
#endif
    }

#if !DOOM_TINY
    if (gamestate == GS_LEVEL && !automapactive && scaledviewwidth != SCREENWIDTH)
    {
	if (menuactive || menuactivestate || !viewactivestate)
	    borderdrawcount = 3;
	if (borderdrawcount)
	{
#if !NO_RDRAW
	    R_DrawViewBorder ();
#endif
	    borderdrawcount--;
	}
    }
#endif

    if (testcontrols)
    {
#if !NO_USE_MOUSE
        V_DrawMouseSpeedBox(testcontrols_mousespeed);
#endif
    }

#if !DOOM_TINY
    menuactivestate = menuactive;
    viewactivestate = viewactive;
    inhelpscreensstate = inhelpscreens;
#endif
    oldgamestate = wipegamestate = gamestate;

    if (paused)
    {
        int y;
	if (automapactive)
	    y = 4;
	else
	    y = viewwindowy+4;
	V_DrawPatchDirect(viewwindowx + (scaledviewwidth - 68) / 2, y, VPATCH_HANDLE(VPATCH_NAME(M_PAUSE)));
    }
#if DOOM_TINY
    }
#endif

#if PICO_DOOM
    if (dd_trace) {
        printf("DBG: dd before pd_end_frame wipe=%d\n", (int)wipe);
        fflush(stdout);
    }
    pd_end_frame(wipe);
    if (dd_trace) {
        printf("DBG: dd after pd_end_frame\n");
        fflush(stdout);
    }
#else
    M_Drawer ();
#endif
    NetUpdate ();
    if (dd_trace) {
        printf("DBG: dd done\n");
        fflush(stdout);
        dd_dbg++;
    }

    return wipe;
}

static void EnableLoadingDisk(void)
{
    const char *disk_lump_name;

    if (show_diskicon)
    {
        if (M_CheckParm("-cdrom") > 0)
        {
            disk_lump_name = DEH_String("STCDROM");
        }
        else
        {
            disk_lump_name = DEH_String("STDISK");
        }

        V_EnableLoadingDisk(disk_lump_name,
                            SCREENWIDTH - LOADING_DISK_W,
                            SCREENHEIGHT - LOADING_DISK_H);
    }
}

void D_BindVariables(void)
{
    int i;

    M_ApplyPlatformDefaults();

    I_BindInputVariables();
    I_BindVideoVariables();
#if !NO_USE_JOYSTICK
    I_BindJoystickVariables();
#endif
    I_BindSoundVariables();

    M_BindBaseControls();
    M_BindWeaponControls();
    M_BindMapControls();
    M_BindMenuControls();
    M_BindChatControls(MAXPLAYERS);

    key_multi_msgplayer[0] = HUSTR_KEYGREEN;
    key_multi_msgplayer[1] = HUSTR_KEYINDIGO;
    key_multi_msgplayer[2] = HUSTR_KEYBROWN;
    key_multi_msgplayer[3] = HUSTR_KEYRED;

#if !NO_USE_NET
    NET_BindVariables();
#endif

    M_BindIntISB8Variable("mouse_sensitivity",  &mouseSensitivity);
    M_BindIntVariable("sfx_volume",             &sfxVolume);
    M_BindIntVariable("music_volume",           &musicVolume);
    M_BindIntISB8Variable("show_messages",      &showMessages);
    M_BindIntISB8Variable("screenblocks",       &screenblocks);
    M_BindIntISB8Variable("detaillevel",        &detailLevel);
    M_BindIntVariable("snd_channels",           &snd_channels);
    M_BindIntISB8Variable("vanilla_savegame_limit", &vanilla_savegame_limit);
    M_BindIntISB8Variable("vanilla_demo_limit",     &vanilla_demo_limit);
    M_BindIntISB8Variable("show_endoom",            &show_endoom);
#if !DOOM_TINY
    M_BindIntVariable("show_diskicon",          &show_diskicon);

    for (i=0; i<10; ++i)
    {
        char buf[12];

        M_snprintf(buf, sizeof(buf), "chatmacro%i", i);
        M_BindStringVariable(buf, &chat_macros[i]);
    }
#endif
}

boolean D_GrabMouseCallback(void)
{
    if (drone)
        return false;

    if (menuactive || paused)
        return false;

    return (gamestate == GS_LEVEL) && !demoplayback && !advancedemo;
}

void D_RunFrame()
{
    static uint8_t rf_dbg = 0;
    boolean rf_trace = (rf_dbg < 3);
    if (rf_trace) {
        printf("DBG: rf TryRunTics\n");
        fflush(stdout);
    }

#if !DOOM_TINY
    int nowtime;
    int tics;
    static int wipestart;
    static boolean wipe;

    if (wipe)
    {
        do
        {
            nowtime = I_GetTime ();
            tics = nowtime - wipestart;
            I_Sleep(1);
        } while (tics <= 0);

        wipestart = nowtime;
        wipe = !wipe_ScreenWipe(wipe_Melt
                               , 0, 0, SCREENWIDTH, SCREENHEIGHT, tics);
        I_UpdateNoBlit ();
        M_Drawer ();
        I_FinishUpdate ();
        if (rf_trace) rf_dbg++;
        return;
    }
#endif

    I_StartFrame ();

    TryRunTics ();

    if (rf_trace) {
        printf("DBG: rf S_UpdateSounds\n");
        fflush(stdout);
    }
    S_UpdateSounds (players[consoleplayer].mo);

    if (screenvisible && !nodrawers)
    {
        if (rf_trace) {
            printf("DBG: rf D_Display\n");
            fflush(stdout);
        }
#if !DOOM_TINY
        if ((wipe = D_Display ()))
        {
            wipe_EndScreen(0, 0, SCREENWIDTH, SCREENHEIGHT);

            wipestart = I_GetTime () - 1;
        } else {
            if (rf_trace) {
                printf("DBG: rf I_FinishUpdate\n");
                fflush(stdout);
            }
            I_FinishUpdate ();
        }
#else
        D_Display();
#endif
    }
    if (rf_trace) {
        printf("DBG: rf done\n");
        fflush(stdout);
        rf_dbg++;
    }
}

void D_DoomLoop (void)
{
    if (gamevariant == bfgedition &&
        (demorecording || (gameaction == ga_playdemo) || netgame))
    {
        printf(" WARNING: You are playing using one of the Doom Classic\n"
               " IWAD files shipped with the Doom 3: BFG Edition. These are\n"
               " known to be incompatible with the regular IWAD files and\n"
               " may cause demos and network games to get out of sync.\n");
    }

#if !NO_DEMO_RECORDING
    if (demorecording)
	G_BeginRecording ();
#endif

    main_loop_started = true;

    printf("DBG: D_DoomLoop start\n");
    fflush(stdout);

    I_SetWindowTitle(gamedescription);
    I_GraphicsCheckCommandLine();
#if !NO_USE_MOUSE
    I_SetGrabMouseCallback(D_GrabMouseCallback);
#endif
    printf("DBG: before I_InitGraphics\n");
    fflush(stdout);
    I_InitGraphics();
    printf("DBG: after I_InitGraphics\n");
    fflush(stdout);
#if USB_SUPPORT
    printf("Sleeping 2s for USB devices\n");
    absolute_time_t end_time = make_timeout_time_ms(2000);
    do {
        tuh_task();
    } while (!time_reached(end_time));
#endif
    EnableLoadingDisk();

    printf("DBG: before TryRunTics\n");
    fflush(stdout);
    TryRunTics();
    printf("DBG: after TryRunTics\n");
    fflush(stdout);

    V_RestoreBuffer();
    R_ExecuteSetViewSize();

    printf("DBG: before D_StartGameLoop\n");
    fflush(stdout);
    D_StartGameLoop();
    printf("DBG: after D_StartGameLoop\n");
    fflush(stdout);

    if (testcontrols)
    {
        wipegamestate = gamestate;
    }

    while (1)
    {
        static uint32_t dbg_frames = 0;
        if (dbg_frames < 5 || (dbg_frames % 100) == 0) {
            printf("DBG: frame %lu gs=%d\n", (unsigned long)dbg_frames, (int)gamestate);
            fflush(stdout);
        }
        dbg_frames++;
        D_RunFrame();
#if PICO_DOOM_INFO
        static uint8_t x = 0;
        if (!++x) {
            printf ("free zone memory: 0x%x\n", Z_FreeMemory());
        }
#endif
    }
}

int             demosequence;
int             pagetic;
const char                    *pagename;

void D_PageTicker (void)
{
    if (--pagetic < 0)
	D_AdvanceDemo ();
}

void D_PageDrawer (void)
{
#if !NO_PAGE_DRAWER && !DOOM_TINY
    V_DrawPatch (0, 0, W_CacheLumpName(pagename, PU_CACHE));
#endif
}

void D_AdvanceDemo (void)
{
    advancedemo = true;
}

void D_DoAdvanceDemo (void)
{
    players[consoleplayer].playerstate = PST_LIVE;
    advancedemo = false;
    usergame = false;
    paused = false;
    gameaction = ga_nothing;

#if !DOOM_TINY
    if (gameversion == exe_ultimate || gameversion == exe_final)
#else
    if (gameversion == exe_ultimate)
#endif
      demosequence = (demosequence+1)%7;
    else
      demosequence = (demosequence+1)%6;

    switch (demosequence)
    {
      case 0:
	if ( gamemode == commercial )
	    pagetic = TICRATE * 11;
	else
	    pagetic = 170;
	gamestate = GS_DEMOSCREEN;
	pagename = DEH_String("TITLEPIC");
	if ( gamemode == commercial )
	  S_StartMusic(mus_dm2ttl);
	else
	  S_StartMusic (mus_intro);
	break;
      case 1:
	G_DeferedPlayDemo(DEH_String("demo1"));
	break;
      case 2:
	pagetic = 200;
	gamestate = GS_DEMOSCREEN;
	pagename = DEH_String("CREDIT");
	break;
      case 3:
	G_DeferedPlayDemo(DEH_String("demo2"));
	break;
      case 4:
	gamestate = GS_DEMOSCREEN;
	if ( gamemode == commercial)
	{
	    pagetic = TICRATE * 11;
	    pagename = DEH_String("TITLEPIC");
	    S_StartMusic(mus_dm2ttl);
	}
	else
	{
	    pagetic = 200;

	    if (gameversion >= exe_ultimate)
	      pagename = DEH_String("CREDIT");
	    else
	      pagename = DEH_String("HELP2");
	}
	break;
      case 5:
	G_DeferedPlayDemo(DEH_String("demo3"));
	break;
      case 6:
	G_DeferedPlayDemo(DEH_String("demo4"));
	break;
    }

    if (gamevariant == bfgedition && !strcasecmp(pagename, "TITLEPIC")
        && W_CheckNumForName("titlepic") < 0)
    {
        pagename = DEH_String("INTERPIC");
    }
}

void D_StartTitle (void)
{
    gameaction = ga_nothing;
    demosequence = -1;
    D_AdvanceDemo ();
}

static const char *banners[] =
{
    "                         "
    "DOOM 2: Hell on Earth v%i.%i"
    "                           ",
    "                         "
    "DOOM 2: Hell on Earth v%i.%i66"
    "                          ",
    "                            "
    "DOOM Shareware Startup v%i.%i"
    "                           ",
    "                            "
    "DOOM Registered Startup v%i.%i"
    "                           ",
    "                          "
    "DOOM System Startup v%i.%i"
    "                          ",
    "                          "
    "DOOM System Startup v%i.%i66"
    "                          "
    "                         "
    "The Ultimate DOOM Startup v%i.%i"
    "                        ",
    "                     "
    "DOOM 2: TNT - Evilution v%i.%i"
    "                           ",
    "                   "
    "DOOM 2: Plutonia Experiment v%i.%i"
    "                           ",
};

static char *GetGameName(char *gamename)
{
#if !NO_USE_DEH
    size_t i;
    const char *deh_sub;

    for (i=0; i<arrlen(banners); ++i)
    {
        deh_sub = DEH_String(banners[i]);

        if (deh_sub != banners[i])
        {
            size_t gamename_size;
            int version;

            gamename_size = strlen(deh_sub) + 10;
            gamename = Z_Malloc(gamename_size, PU_STATIC, 0);
            version = G_VanillaVersionCode();
            M_snprintf(gamename, gamename_size, deh_sub,
                       version / 100, version % 100);

            while (gamename[0] != '\0' && isspace(gamename[0]))
            {
                memmove(gamename, gamename + 1, gamename_size - 1);
            }

            while (gamename[0] != '\0' && isspace(gamename[strlen(gamename)-1]))
            {
                gamename[strlen(gamename) - 1] = '\0';
            }

            return gamename;
        }
    }
#endif
    return gamename;
}

static void SetMissionForPackName(const char *pack_name)
{
    int i;
    static const struct
    {
        const char *name;
        int mission;
    } packs[] = {
        { "doom2",    doom2 },
        { "tnt",      pack_tnt },
        { "plutonia", pack_plut },
    };

    for (i = 0; i < arrlen(packs); ++i)
    {
        if (!strcasecmp(pack_name, packs[i].name))
        {
            gamemission = packs[i].mission;
            return;
        }
    }

    printf("Valid mission packs are:\n");

    for (i = 0; i < arrlen(packs); ++i)
    {
        printf("\t%s\n", packs[i].name);
    }

    I_Error("Unknown mission pack name: %s", pack_name);
}

void D_IdentifyVersion(void)
{
    if (gamemission == mission_none)
    {
        if (W_CheckNumForName("MAP01") >= 0) {
            gamemission = doom2;
        } else if (W_CheckNumForName("E1M1") >= 0) {
            gamemission = doom;
        }

        if (gamemission == mission_none)
        {
            I_Error("Unknown or invalid IWAD file.");
        }
    }
#if !DEMO1_ONLY
    if (logical_gamemission == doom)
    {
        if (W_CheckNumForName("E4M1") > 0)
        {
            gamemode = retail;
        }
        else if (W_CheckNumForName("E3M1") > 0)
        {
            gamemode = registered;
        }
        else
        {
            gamemode = shareware;
        }
    }
    else
    {
        int p;

        gamemode = commercial;

#if !NO_USE_ARGS
        p = M_CheckParmWithArgs("-pack", 1);
        if (p > 0)
        {
            SetMissionForPackName(myargv[p + 1]);
        }
#endif
    }
#endif
}

void D_SetGameDescription(void)
{
#if !DEMO1_ONLY
    gamedescription = "Unknown";
    if (logical_gamemission == doom)
    {
        if (gamevariant == freedoom)
        {
            gamedescription = GetGameName("Freedoom: Phase 1");
        }
        else if (gamemode == retail)
        {
            gamedescription = GetGameName("The Ultimate DOOM");
        }
        else if (gamemode == registered)
        {
            gamedescription = GetGameName("DOOM Registered");
        }
        else if (gamemode == shareware)
        {
            gamedescription = GetGameName("DOOM Shareware");
        }
    }
    else
    {
        if (gamevariant == freedm)
        {
            gamedescription = GetGameName("FreeDM");
        }
        else if (gamevariant == freedoom)
        {
            gamedescription = GetGameName("Freedoom: Phase 2");
        }
        else if (logical_gamemission == doom2)
        {
            gamedescription = GetGameName("DOOM 2: Hell on Earth");
        }
        else if (logical_gamemission == pack_plut)
        {
            gamedescription = GetGameName("DOOM 2: Plutonia Experiment");
        }
        else if (logical_gamemission == pack_tnt)
        {
            gamedescription = GetGameName("DOOM 2: TNT - Evilution");
        }
    }
#else
    gamedescription = GetGameName("DOOM Shareware");
#endif
}

char            title[128];

static boolean D_AddFile(const char *filename)
{
    wad_file_t *handle;

    handle = W_AddFile(filename);

    return handle != NULL;
}

static const char *copyright_banners[] =
{
    "===========================================================================\n"
    "ATTENTION:  This version of DOOM has been modified.  If you would like to\n"
    "get a copy of the original game, call 1-800-IDGAMES or see the readme file.\n"
    "        You will not receive technical support for modified games.\n"
    "                      press enter to continue\n"
    "===========================================================================\n",

    "===========================================================================\n"
    "                 Commercial product - do not distribute!\n"
    "         Please report software piracy to the SPA: 1-800-388-PIR8\n"
    "===========================================================================\n",

    "===========================================================================\n"
    "                                Shareware!\n"
    "===========================================================================\n"
};

void PrintDehackedBanners(void)
{
#if !NO_USE_DEH
    size_t i;

    for (i=0; i<arrlen(copyright_banners); ++i)
    {
        const char *deh_s;

        deh_s = DEH_String(copyright_banners[i]);

        if (deh_s != copyright_banners[i])
        {
            printf("%s", deh_s);

            if (deh_s[strlen(deh_s) - 1] != '\n')
            {
                printf("\n");
            }
        }
    }
#endif
}

static struct
{
    const char *description;
    const char *cmdline;
    GameVersion_t version;
} gameversions[] = {
    {"Doom 1.666",           "1.666",      exe_doom_1_666},
    {"Doom 1.7/1.7a",        "1.7",        exe_doom_1_7},
    {"Doom 1.8",             "1.8",        exe_doom_1_8},
    {"Doom 1.9",             "1.9",        exe_doom_1_9},
#if !DOOM_ONLY
    {"Hacx",                 "hacx",       exe_hacx},
#endif
    {"Ultimate Doom",        "ultimate",   exe_ultimate},
    {"Final Doom",           "final",      exe_final},
    {"Final Doom (alt)",     "final2",     exe_final2},
#if !DOOM_ONLY
    {"Chex Quest",           "chex",       exe_chex},
#endif
    { NULL,                  NULL,         0},
};

static void InitGameVersion(void)
{
    should_be_const byte *demolump;
    char demolumpname[6];
    int demoversion;
    int p;
    int i;
    boolean status;

#if !NO_USE_ARGS
    p = M_CheckParmWithArgs("-gameversion", 1);

    if (p)
    {
        for (i=0; gameversions[i].description != NULL; ++i)
        {
            if (!strcmp(myargv[p+1], gameversions[i].cmdline))
            {
                gameversion = gameversions[i].version;
                break;
            }
        }

        if (gameversions[i].description == NULL)
        {
            printf("Supported game versions:\n");

            for (i=0; gameversions[i].description != NULL; ++i)
            {
                printf("\t%s (%s)\n", gameversions[i].cmdline,
                        gameversions[i].description);
            }

            I_Error("Unknown game version '%s'", myargv[p+1]);
        }
    }
    else
#endif
    {
        if (gamemission_is_chex(gamemission))
        {
#if !DOOM_ONLY
            gameversion = exe_chex;
#endif
        }
        else if (gamemission_is_hacx(gamemission))
        {
#if !DOOM_ONLY
            gameversion = exe_hacx;
#endif
        }
        else if (gamemode == shareware || gamemode == registered
              || (gamemode == commercial && gamemission == doom2))
        {
            gameversion = exe_doom_1_9;

            for (i = 1; i <= 3; ++i)
            {
                M_snprintf(demolumpname, 6, "demo%i", i);
                if (W_CheckNumForName(demolumpname) > 0)
                {
                    demolump = W_CacheLumpName(demolumpname, PU_STATIC);
                    demoversion = demolump[0];
                    W_ReleaseLumpName(demolumpname);
                    status = true;
                    switch (demoversion)
                    {
                        case 106:
                            gameversion = exe_doom_1_666;
                            break;
                        case 107:
                            gameversion = exe_doom_1_7;
                            break;
                        case 108:
                            gameversion = exe_doom_1_8;
                            break;
                        case 109:
                            gameversion = exe_doom_1_9;
                            break;
                        default:
                            status = false;
                            break;
                    }
                    if (status)
                    {
                        break;
                    }
                }
            }
        }
        else if (gamemode == retail)
        {
            gameversion = exe_ultimate;
        }
        else if (gamemode == commercial)
        {
            gameversion = exe_final;
        }
    }

#if !DEMO1_ONLY
    if (gameversion < exe_ultimate && gamemode == retail)
    {
        gamemode = registered;
    }
#endif

    if (gameversion < exe_final && gamemode == commercial
     && (gamemission == pack_tnt || gamemission == pack_plut))
    {
        gamemission = doom2;
    }
}

void PrintGameVersion(void)
{
    int i;

    for (i=0; gameversions[i].description != NULL; ++i)
    {
        if (gameversions[i].version == gameversion)
        {
            printf("Emulating the behavior of the "
                   "'%s' executable.\n", gameversions[i].description);
            break;
        }
    }
}

#if !NO_USE_ENDDOOM
void D_Endoom(void)
{
    should_be_const byte *endoom;

#if !DOOM_TINY
    if (!show_endoom || !main_loop_started
     || screensaver_mode || M_CheckParm("-testcontrols") > 0)
    {
        return;
    }
#endif

    endoom = W_CacheLumpName(DEH_String("ENDOOM"), PU_STATIC);

    I_Endoom(endoom);
}
#endif
#if !NO_USE_DEH
static void LoadIwadDeh(void)
{
    if (gamevariant == freedoom || gamevariant == freedm)
    {
        DEH_LoadLumpByName("DEHACKED", false, true);
    }

    if (gameversion == exe_hacx)
    {
        if (!DEH_LoadLumpByName("DEHACKED", true, false))
        {
            I_Error("DEHACKED lump not found.  Please check that this is the "
                    "Hacx v1.2 IWAD.");
        }
    }

    if (gameversion == exe_chex)
    {
        char *chex_deh = NULL;
        char *dirname;

        dirname = M_DirName(iwadfile);
        chex_deh = M_StringJoin(dirname, DIR_SEPARATOR_S, "chex.deh", NULL);
        free(dirname);

        if (!M_FileExists(chex_deh))
        {
            free(chex_deh);
            chex_deh = D_FindWADByName("chex.deh");
        }

        if (chex_deh == NULL)
        {
            I_Error("Unable to find Chex Quest dehacked file (chex.deh).\n"
                    "The dehacked file is required in order to emulate\n"
                    "chex.exe correctly.  It can be found in your nearest\n"
                    "/idgames repository mirror at:\n\n"
                    "   utils/exe_edit/patches/chexdeh.zip");
        }

        if (!DEH_LoadFile(chex_deh))
        {
            I_Error("Failed to load chex.deh needed for emulating chex.exe.");
        }
    }
}
#endif

#if !NO_DEMO_RECORDING || !PICO_NO_TIMING_DEMO
static void G_CheckDemoStatusAtExit (void)
{
    G_CheckDemoStatus();
}
#endif

void D_DoomMain (void)
{
    int p;
    char file[256];
    char demolumpname[9];

#if !NO_USE_ENDDOOM && !PICO_DOOM
    I_AtExit(D_Endoom, false);
#endif

    I_PrintBanner(PACKAGE_STRING);

    DEH_printf("Z_Init: Init zone memory allocation daemon. \n");
    Z_Init ();

#if !NO_USE_NET
    if (M_CheckParm("-dedicated") > 0)
    {
        printf("Dedicated server mode.\n");
        NET_DedicatedServer();
    }

    if (M_CheckParm("-search"))
    {
        NET_MasterQuery();
        exit(0);
    }

    p = M_CheckParmWithArgs("-query", 1);

    if (p)
    {
        NET_QueryAddress(myargv[p+1]);
        exit(0);
    }

    if (M_CheckParm("-localsearch"))
    {
        NET_LANQuery();
        exit(0);
    }
#endif

#if !NO_USE_ARGS
    nomonsters = M_CheckParm ("-nomonsters");
    respawnparm = M_CheckParm ("-respawn");
    fastparm = M_CheckParm ("-fast");
    devparm = M_CheckParm ("-devparm");
    I_DisplayFPSDots(devparm);

    if (M_CheckParm ("-deathmatch"))
	deathmatch = 1;

    if (M_CheckParm ("-altdeath"))
	deathmatch = 2;

    if (devparm)
	DEH_printf(D_DEVSTR);
#endif

#ifdef _WIN32
    if (M_ParmExists("-cdrom"))
    {
        printf(D_CDROM);
        M_SetConfigDir("c:\\doomdata\\");
    }
    else
#endif
    {
        M_SetConfigDir(NULL);
    }

#if !NO_USE_ARGS
    if ( (p=M_CheckParm ("-turbo")) )
    {
	int     scale = 200;
	extern int forwardmove[2];
	extern int sidemove[2];

	if (p<myargc-1)
	    scale = atoi (myargv[p+1]);
	if (scale < 10)
	    scale = 10;
	if (scale > 400)
	    scale = 400;
        DEH_printf("turbo scale: %i%%\n", scale);
	forwardmove[0] = forwardmove[0]*scale/100;
	forwardmove[1] = forwardmove[1]*scale/100;
	sidemove[0] = sidemove[0]*scale/100;
	sidemove[1] = sidemove[1]*scale/100;
    }
#endif

#if !DOOM_TINY
    DEH_printf("V_Init: allocate screens.\n");
#endif
    V_Init ();

    DEH_printf("M_LoadDefaults: Load system defaults.\n");
    M_SetConfigFilenames("default.cfg", PROGRAM_PREFIX "doom.cfg");
    D_BindVariables();
    M_LoadDefaults();

#if !NO_USE_SAVE_CONFIG
    I_AtExit(M_SaveDefaults, false);
#endif

#if !NO_FILE_ACCESS && !DOOM_TINY
    iwadfile = D_FindIWAD(IWAD_MASK_DOOM, &gamemission);

    if (iwadfile == NULL)
    {
        I_Error("Game mode indeterminate.  No IWAD file was found.  Try\n"
                "specifying one with the '-iwad' command line parameter.\n");
    }
#endif

#if !DOOM_TINY
    modifiedgame = false;
#endif

    DEH_printf("W_Init: Init WADfiles.\n");
#if !NO_FILE_ACCESS && !DOOM_TINY
    D_AddFile(iwadfile);
#else
    D_AddFile("");
#endif
    int numiwadlumps = numlumps;

#if !DOOM_TINY
    W_CheckCorrectIWAD(doom);
#else
    gamemission = IdentifyIWADByName(whdheader->name);
#endif

    D_IdentifyVersion();
    InitGameVersion();

#if !DEMO1_ONLY
    if (W_CheckNumForName("FREEDOOM") >= 0)
    {
        if (W_CheckNumForName("FREEDM") >= 0)
        {
            gamevariant = freedm;
        }
        else
        {
            gamevariant = freedoom;
        }
    }
    else if (W_CheckNumForName("DMENUPIC") >= 0)
    {
        gamevariant = bfgedition;
    }
#endif

#if !NO_USE_DEH
    if (!M_ParmExists("-nodeh"))
    {
        LoadIwadDeh();
    }

    if (gamevariant == bfgedition)
    {
        printf("BFG Edition: Using workarounds as needed.\n");
        DEH_AddStringReplacement(HUSTR_31, "level 31: idkfa");
        DEH_AddStringReplacement(HUSTR_32, "level 32: keen");
        DEH_AddStringReplacement(PHUSTR_1, "level 33: betray");
        DEH_AddStringReplacement("M_GDHIGH", "M_MSGON");
        DEH_AddStringReplacement("M_GDLOW", "M_MSGOFF");
        DEH_AddStringReplacement("M_SCRNSZ", "M_DISP");
    }
#endif

#if !USE_SINGLE_IWAD
    if (!M_ParmExists("-noautoload") && gamemode != shareware)
    {
        char *autoload_dir;
        autoload_dir = M_GetAutoloadDir(D_SaveGameIWADName(gamemission));
        DEH_AutoLoadPatches(autoload_dir);
        W_AutoLoadWADs(autoload_dir);
        free(autoload_dir);
    }
#endif

#if !NO_USE_DEH
    DEH_ParseCommandLine();
#endif

#if !DOOM_TINY
    modifiedgame = W_ParseCommandLine();
#endif

#if !NO_USE_ARGS
    p = M_CheckParmWithArgs ("-playdemo", 1);

    if (!p)
    {
	p = M_CheckParmWithArgs("-timedemo", 1);
    }

    if (p)
    {
        char *uc_filename = strdup(myargv[p + 1]);
        M_ForceUppercase(uc_filename);

        if (M_StringEndsWith(uc_filename, ".LMP"))
        {
            M_StringCopy(file, myargv[p + 1], sizeof(file));
        }
        else
        {
            DEH_snprintf(file, sizeof(file), "%s.lmp", myargv[p+1]);
        }

        free(uc_filename);

        if (D_AddFile(file))
        {
            M_StringCopy(demolumpname, lumpinfo[numlumps - 1]->name,
                         sizeof(demolumpname));
        }
        else
        {
            M_StringCopy(demolumpname, myargv[p + 1], sizeof(demolumpname));
        }

        printf("Playing demo %s.\n", file);
    }
#endif

#if !NO_DEMO_RECORDING || !PICO_NO_TIMING_DEMO
    I_AtExit(G_CheckDemoStatusAtExit, true);
#endif

#if !USE_WHD
    W_GenerateHashTable();
#endif

#if !NO_USE_DEH
    if (M_ParmExists("-dehlump"))
    {
        int i, loaded = 0;

        for (i = numiwadlumps; i < numlumps; ++i)
        {
            if (!strncmp(lumpinfo[i]->name, "DEHACKED", 8))
            {
                DEH_LoadLump(i, false, false);
                loaded++;
            }
        }

        printf("  loaded %i DEHACKED lumps from PWAD files.\n", loaded);
    }
#endif

    D_SetGameDescription();

#if !NO_USE_SAVE && !NO_FILE_ACCESS
#if DOOM_TINY && !PICO_ON_DEVICE
    savegamedir = "./";
#else
    savegamedir = M_GetSaveGameDir(D_SaveGameIWADName(gamemission));
#endif
#endif

    if (modifiedgame && (gamevariant != freedoom))
    {
	char name[23][8]=
	{
	    "e2m1","e2m2","e2m3","e2m4","e2m5","e2m6","e2m7","e2m8","e2m9",
	    "e3m1","e3m3","e3m3","e3m4","e3m5","e3m6","e3m7","e3m8","e3m9",
	    "dphoof","bfgga0","heada1","cybra1","spida1d1"
	};
	int i;

	if ( gamemode == shareware)
	    I_Error(DEH_String("\nYou cannot -file with the shareware "
			       "version. Register!"));

	if (gamemode == registered)
	    for (i = 0;i < 23; i++)
		if (W_CheckNumForName(name[i])<0)
		    I_Error(DEH_String("\nThis is not the registered version."));
    }

#if !USE_WHD
    if (W_CheckNumForName("SS_START") >= 0
     || W_CheckNumForName("FF_END") >= 0)
    {
        I_PrintDivider();
        printf(" WARNING: The loaded WAD file contains modified sprites or\n"
               " floor textures.  You may want to use the '-merge' command\n"
               " line option instead of '-file'.\n");
    }
#endif

    I_PrintStartupBanner(gamedescription);
    PrintDehackedBanners();

#if !DEMO1_ONLY
    if (gamevariant == freedoom)
    {
        printf(" WARNING: You are playing using one of the Freedoom IWAD\n"
               " files, which might not work in this port. See this page\n"
               " for more information on how to play using Freedoom:\n"
               "   https://www.chocolate-doom.org/wiki/index.php/Freedoom\n");
        I_PrintDivider();
    }
#endif

    DEH_printf("I_Init: Setting up machine state.\n");
    I_CheckIsScreensaver();
    I_InitTimer();
#if !NO_USE_JOYSTICK
    I_InitJoystick();
#endif
    I_InitSound(true);
    I_InitMusic();

#if !NO_USE_NET
    printf ("NET_Init: Init network subsystem.\n");
    NET_Init ();
    D_ConnectNetGame();
#endif

    startskill = sk_medium;
    startepisode = 1;
    startmap = 1;

#if !NO_USE_ARGS
    p = M_CheckParmWithArgs("-skill", 1);

    if (p)
    {
	startskill = myargv[p+1][0]-'1';
	autostart = true;
    }

    p = M_CheckParmWithArgs("-episode", 1);

    if (p)
    {
	startepisode = myargv[p+1][0]-'0';
	startmap = 1;
	autostart = true;
    }
#endif

    timelimit = 0;

#if !NO_USE_ARGS
    p = M_CheckParmWithArgs("-timer", 1);

    if (p)
    {
	timelimit = atoi(myargv[p+1]);
    }
#endif

    p = M_CheckParm ("-avg");

    if (p)
    {
	timelimit = 20;
    }

#if !NO_USE_ARGS
    p = M_CheckParmWithArgs("-warp", 1);

    if (p)
    {
        if (gamemode == commercial)
            startmap = atoi (myargv[p+1]);
        else
        {
            startepisode = myargv[p+1][0]-'0';

            if (p + 2 < myargc)
            {
                startmap = myargv[p+2][0]-'0';
            }
            else
            {
                startmap = 1;
            }
        }
        autostart = true;
    }

    p = M_CheckParm("-testcontrols");

    if (p > 0)
    {
        startepisode = 1;
        startmap = 1;
        autostart = true;
        testcontrols = true;
    }

#if !NO_USE_LOAD
    p = M_CheckParmWithArgs("-loadgame", 1);

    if (p)
    {
        startloadgame = atoi(myargv[p+1]);
    }
    else
#endif
    {
#if !DOOM_TINY
        startloadgame = -1;
#endif
    }
#endif

    DEH_printf("M_Init: Init miscellaneous info.\n");
    M_Init ();

    DEH_printf("R_Init: Init DOOM refresh daemon - ");
    R_Init ();

    DEH_printf("\nP_Init: Init Playloop state.\n");
    P_Init ();

    DEH_printf("S_Init: Setting up sound.\n");
    S_Init (sfxVolume * 8, musicVolume * 8);

#if !USE_PICO_NET
    DEH_printf("D_CheckNetGame: Checking network game status.\n");
#endif
    D_CheckNetGame ();

    PrintGameVersion();

    DEH_printf("HU_Init: Setting up heads up display.\n");
    HU_Init ();

    DEH_printf("ST_Init: Init status bar.\n");
    ST_Init ();
    printf("DBG: after ST_Init\n");
    fflush(stdout);

    if (gamemode == commercial && W_CheckNumForName("map01") < 0)
        storedemo = true;

    if (M_CheckParmWithArgs("-statdump", 1))
    {
        I_AtExit(StatDump, true);
        DEH_printf("External statistics registered.\n");
    }

#if !NO_USE_ARGS
#if !NO_DEMO_RECORDING
    p = M_CheckParmWithArgs("-record", 1);

    if (p)
    {
	G_RecordDemo (myargv[p+1]);
	autostart = true;
    }
#endif
    p = M_CheckParmWithArgs("-playdemo", 1);
    if (p)
    {
	singledemo = true;
	G_DeferedPlayDemo (demolumpname);
	D_DoomLoop ();
    }

    p = M_CheckParmWithArgs("-timedemo", 1);
    if (p)
    {
	G_TimeDemo (demolumpname);
	D_DoomLoop ();
    }
#endif

#if !DO_TINY
    if (startloadgame >= 0)
    {
        M_StringCopy(file, P_SaveGameFile(startloadgame), sizeof(file));
	G_LoadGame(file);
    }
#endif

    if (gameaction != ga_loadgame )
    {
	if (autostart || netgame) {
	    printf("DBG: before G_InitNew\n");
	    fflush(stdout);
	    G_InitNew (startskill, startepisode, startmap);
	    printf("DBG: after G_InitNew\n");
	    fflush(stdout);
	} else {
	    printf("DBG: before D_StartTitle\n");
	    fflush(stdout);
	    D_StartTitle ();
	    printf("DBG: after D_StartTitle\n");
	    fflush(stdout);
	}
    }

    {
        extern void I_InputInit(void);
        I_InputInit();
    }

    printf("DBG: before D_DoomLoop\n");
    fflush(stdout);
    D_DoomLoop ();
}
