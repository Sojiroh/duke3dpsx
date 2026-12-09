//-------------------------------------------------------------------------
/*
Copyright (C) 1996, 2003 - 3D Realms Entertainment

This file is part of Duke Nukem 3D version 1.5 - Atomic Edition

Duke Nukem 3D is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

Original Source: 1996 - Todd Replogle
Prepared for public release: 03/21/2003 - Charlie Wiederhold, 3D Realms
*/
//-------------------------------------------------------------------------

/* PS1 port: audio is implemented over the SPU (src/ps1/spu_fx.c, spu_music.c).
   Differences from the DOS original, all marked with PS1: comments:
   - Sound[num].ptr points to an fx_sample descriptor (sfxdesc[num]) instead of VOC bytes; the
     ADPCM data lives in SPU RAM (LRU cache) and is loaded from DUKE.DAT on demand;
   - playmusic() hands the song name to MUSIC_PlaySong() (streamed event stream, no MIDI in RAM);
   - audio_update() is called once per frame by the main loop;
   - errors are logged instead of exiting (there is no DOS to return to). */

#include <stdio.h>
#include <string.h>
#include "types.h"
#include "sndcards.h"
#include "fx_man.h"
#include "music.h"
#include "util_lib.h"
#include "duke3d.h"


#define LOUDESTVOLUME 150

long backflag,numenvsnds;
static long soundsplaying;   /* PS1: sum of Sound[].num, lets pan3dsound() skip its scan */

/* PS1: per-sound sample descriptors (Sound[num].ptr points here) */
static fx_sample sfxdesc[NUM_SOUNDS];
static unsigned char sfxstate[NUM_SOUNDS];  /* 0 not registered, 1 registered, 2 missing in DUKE.DAT */

/* PS1: look the sound up in the pack and fill its descriptor. Returns 1 if the sample exists. */
/* quiet=1: level precache (the original getsound() returned silently for missing files; the v1.3D
   GRP lacks 14 sounds its own USER.CON names, e.g. VPISS2.VOC). The message is kept for play time. */
static int sound_register2(unsigned short num, int quiet)
{
    char name[16];
    const PakEntry *e;
    int k;
    fx_sample *d;

    if(sfxstate[num] == 1) return 1;
    if(sfxstate[num] == 2) return 0;
    if(sounds[num][0] == 0) { sfxstate[num] = 2; return 0; }   /* PS1: undefined sound slot: nothing to look up or report */

    for(k=0;k<15 && sounds[num][k];k++)
        name[k] = (sounds[num][k] >= 'a' && sounds[num][k] <= 'z') ? sounds[num][k]-32 : sounds[num][k];
    name[k] = 0;

    e = pak_find(name);
    if(e == NULL)
    {
        sfxstate[num] = 2;
        if(!quiet)
        {
            sprintf(&fta_quotes[113][0],"Sound %s(#%ld) not found.",sounds[num],(long)num);
            FTA(113,&ps[myconnectindex]);
        }
        return 0;
    }

    d = &sfxdesc[num];
    d->magic  = FX_SAMPLE_MAGIC;
    d->sector = e->sector;
    d->size   = e->size;
    d->rate   = (unsigned short)(e->aux & 0xFFFF);
    d->loop   = (soundm[num]&1) ? 1 : 0;
    d->slot   = 0;
    soundsiz[num] = e->size;
    Sound[num].ptr = (char *)d;
    sfxstate[num] = 1;
    return 1;
}

/*
===================
=
= SoundStartup
=
===================
*/

void SoundStartup( void )
   {
   int32 status;

   // if they chose None lets return
   if (FXDevice == NumSoundCards) return;

   // Do special Sound Blaster, AWE32 stuff
   if (
         ( FXDevice == SoundBlaster ) ||
         ( FXDevice == Awe32 )
      )
      {
      int MaxVoices;
      int MaxBits;
      int MaxChannels;

      status = FX_SetupSoundBlaster
                  (
                  BlasterConfig, (int *)&MaxVoices, (int *)&MaxBits, (int *)&MaxChannels
                  );
      }
   else
      {
      status = FX_Ok;
      }

   if ( status == FX_Ok )
      {
      /* PS1: SPU voices are fixed: use them all (actors.c compares numenvsnds with NumVoices) */
      NumVoices = FX_MAXVOICES;
      status = FX_Init( FXDevice, NumVoices, NumChannels, NumBits, MixRate );
      if ( status == FX_Ok )
         {

         FX_SetVolume( FXVolume );
         if (ReverseStereo == 1)
            {
            FX_SetReverseStereo(!FX_GetReverseStereo());
            }
         }
      }
   if ( status != FX_Ok )
      {
      /* PS1: no Error()/exit: log and run without sound effects */
      dbg("SoundStartup: %s\n", FX_ErrorString( FX_Error ));
      FXDevice = NumSoundCards;
      return;
      }

   status = FX_SetCallBack( (void (*)(unsigned long))TestCallBack );

   if ( status != FX_Ok )
      {
      dbg("SoundStartup: %s\n", FX_ErrorString( FX_Error ));
      }
   }

/*
===================
=
= SoundShutdown
=
===================
*/

void SoundShutdown( void )
   {
   int32 status;

   // if they chose None lets return
   if (FXDevice == NumSoundCards)
      return;

   status = FX_Shutdown();
   if ( status != FX_Ok )
      {
      dbg("SoundShutdown: %s\n", FX_ErrorString( FX_Error ));
      }
   }

/*
===================
=
= MusicStartup
=
===================
*/

void MusicStartup( void )
   {
   int32 status;

   // if they chose None lets return
   if ((MusicDevice == NumSoundCards) || (eightytwofifty && numplayers > 1) )
      return;

   // satisfy AWE32 and WAVEBLASTER stuff
   BlasterConfig.Midi = MidiPort;

   status = MUSIC_Init( MusicDevice, MidiPort );

   if ( status == MUSIC_Ok )
      {
      MUSIC_SetVolume( MusicVolume );
      }
   else
   {
      /* PS1: no exit(): log and run without music */
      dbg("MusicStartup: %s\n", MUSIC_ErrorString( MUSIC_ErrorCode ));
      MusicDevice = NumSoundCards;
   }
}

/*
===================
=
= MusicShutdown
=
===================
*/

void MusicShutdown( void )
   {
   int32 status;

   // if they chose None lets return
   if ((MusicDevice == NumSoundCards) || (eightytwofifty && numplayers > 1) )
      return;

   status = MUSIC_Shutdown();
   if ( status != MUSIC_Ok )
      {
      dbg("MusicShutdown: %s\n", MUSIC_ErrorString( MUSIC_ErrorCode ));
      }
   }

int USRHOOKS_GetMem(char **ptr, unsigned long size )
{
   *ptr = malloc(size);

   if (*ptr == NULL)
      return(USRHOOKS_Error);

   return( USRHOOKS_Ok);

}

int USRHOOKS_FreeMem(char *ptr)
{
   free(ptr);
   return( USRHOOKS_Ok);
}

char menunum=0;

void intomenusounds(void)
{
    short i;
    short menusnds[] =
    {
        LASERTRIP_EXPLODE,
        DUKE_GRUNT,
        DUKE_LAND_HURT,
        CHAINGUN_FIRE,
        SQUISHED,
        KICK_HIT,
        PISTOL_RICOCHET,
        PISTOL_BODYHIT,
        PISTOL_FIRE,
        SHOTGUN_FIRE,
        BOS1_WALK,
        RPG_EXPLODE,
        PIPEBOMB_BOUNCE,
        PIPEBOMB_EXPLODE,
        NITEVISION_ONOFF,
        RPG_SHOOT,
        SELECT_WEAPON
    };
    sound(menusnds[menunum++]);
    menunum %= 17;
}

#ifndef PS1_NOAUDIO
#define PS1_NOAUDIO 0
#endif
int ps1_audio_disabled = PS1_NOAUDIO;   /* debug: build with EXTRA_CFLAGS=-DPS1_NOAUDIO=1 */
void playmusic(char *fn)
{
    if (ps1_audio_disabled) return;
    if(MusicToggle == 0) return;
    if(MusicDevice == NumSoundCards) return;
    if(eightytwofifty && numplayers > 1) return;

    /* PS1: the song is streamed from DUKE.DAT by name (e.g. "STALKER.MID") */
    MUSIC_PlaySong( (unsigned char *)fn, MUSIC_LoopSong );
}

/* PS1: make the sound known to the SPU layer (called by precachenecessarysounds()). Sounds of any size are
   preloaded into SPU RAM (sync CD reads at level load) until 75% of the sample cache is used, so play
   time CD reads are rare; the rest loads on first play. */

static int sound_register(unsigned short num) { return sound_register2(num, 0); }

#ifdef PS1_PROF
static int sfx_preloaded;
#endif
/* PS1: level sound preload from SNDGRP (tools/mkdata.py add_sound_group).  SNDMAP = nmaps (aux) table entries
   { char name[16] (map file name, "*" = any other map); u32 first record; u32 record count } followed by the
   records { u16 sound, u16 0, u32 byte offset in SNDGRP, u32 size } of all maps.  A map's records list the sounds
   its actors/ambience/player can play first (most important first), then the number-order filler, laid out
   contiguously in SNDGRP so that one coalesced CD read fetches ~32 KB. */
#define SNDGRP_MAXREC 192
extern void *tex_staging(void);
extern void tex_quiesce(void);
static int sndmap_name_eq(const char *a, const char *b)
{
    for(;;)
    {
        char ca = *a++, cb = *b++;
        if(ca >= 'a' && ca <= 'z') ca -= 32;
        if(cb >= 'a' && cb <= 'z') cb -= 32;
        if(ca == '.') ca = 0;   /* the CON names the map without extension, SNDMAP with ".MAP" */
        if(cb == '.') cb = 0;
        if(ca != cb) return 0;
        if(ca == 0) return 1;
    }
}

void sound_preload_group(void)
{
    const PakEntry *gm, *gd;
    struct { unsigned short num, pad; unsigned int sector, size; } recs[SNDGRP_MAXREC];
    fx_sample *list[SNDGRP_MAXREC];
    unsigned long rel[SNDGRP_MAXREC];
    const char *mapname;
    int i, n = 0, nrec, nmaps;
    unsigned int first = 0, cnt = 0;
    long planned;
#ifdef PS1_PROF
    int t0 = video_vsync_count();
#endif

    if (ps1_audio_disabled || SoundToggle == 0 || FXDevice == NumSoundCards) return;
    gm = pak_find("SNDMAP");
    gd = pak_find("SNDGRP");
    if (gm == NULL || gd == NULL) return;
    nmaps = (int)gm->aux;
    if (nmaps * 24 > (int)sizeof(recs) || nmaps * 24 > (int)gm->size) return;
    if (pak_read_bytes(gm, 0, recs, nmaps * 24) < 0) return;
    if (boardfilename[0] != 0 && ud.level_number == 7 && ud.volume_number == 0) mapname = "*";
    else mapname = level_file_names[ud.volume_number*11 + ud.level_number];
    for (i = 0; i < 2 && cnt == 0; i++)   /* this map, then the generic group "*" */
    {
        const char *t = (const char *)recs;
        int k;
        for (k = 0; k < nmaps; k++, t += 24)
            if (sndmap_name_eq(t, i == 0 ? mapname : "*"))
            {
                first = ((const unsigned int *)t)[4];
                cnt = ((const unsigned int *)t)[5];
                break;
            }
    }
    nrec = (int)cnt;
    if (nrec == 0 || nrec > SNDGRP_MAXREC) return;
    if (pak_read_bytes(gm, nmaps * 24 + first * 12, recs, nrec * 12) < 0) return;

    planned = 0;
    for (i = 0; i < nrec; i++)
    {
        unsigned short num = recs[i].num;
        long sz;
        if (num >= NUM_SOUNDS) continue;
        if (sound_register2(num, 1) == 0) continue;
        sz = (sfxdesc[num].size + 63) & ~63;
        if (sfxdesc[num].size != recs[i].size) continue;
        /* the group is budgeted by mkdata.py; samples left over from the previous level count only once
           they are in this level's list, the others are evicted (LRU) when the room is needed */
        if( (ud.level_number == 0 && ud.volume_number == 0 && (num == 189 || num == 232 || num == 99 || num == 233 || num == 17 ) ) ||
            (planned + sz <= (FX_CacheSize() / 4) * 3) )
        {
            planned += sz;
            if(Sound[num].lock < 2) Sound[num].lock = 2;
            list[n] = &sfxdesc[num];
            rel[n] = recs[i].sector;
            n++;
        }
    }
    if (n == 0) return;
    getpackets();
    tex_quiesce();   /* the 64 KB tile staging buffer is borrowed: no streaming read may use it meanwhile */
    i = FX_PreloadGroup(list, rel, n, gd->sector, tex_staging(), 65536);
#ifdef PS1_PROF
    sfx_preloaded += i;
    dbg("sound group %s: %d/%d sounds preloaded in %d vsyncs, %ld KB planned\n", mapname, i, nrec, video_vsync_count() - t0, planned / 1024);
#endif
}

/* PS1: gameplay (not the menus / title / bonus screens, which have no 3D frame to stall) loads samples asynchronously */
static int sfx_async_ctx(void)
{
    int on = (ps[myconnectindex].gm & MODE_GAME) && !(ps[myconnectindex].gm & MODE_MENU);
    FX_SetAsyncLoads(on);
    return on;
}

char getsound(unsigned short num)
{
    if(num >= NUM_SOUNDS || SoundToggle == 0) return 0;
    if (FXDevice == NumSoundCards) return 0;

    if( sound_register2(num, 1) == 0 ) return 0;

    if( (ud.level_number == 0 && ud.volume_number == 0 && (num == 189 || num == 232 || num == 99 || num == 233 || num == 17 ) ) ||
        (FX_CacheUsed() + ((sfxdesc[num].size + 63) & ~63) <= (FX_CacheSize() / 4) * 3) )
    {
        Sound[num].lock = 2;
        FX_LoadSample(&sfxdesc[num]);
#ifdef PS1_PROF
        sfx_preloaded++;
#endif
    }
    return 1;
}

char loadsound(unsigned short num)
{
    if (ps1_audio_disabled) return 0;
    if(num >= NUM_SOUNDS || SoundToggle == 0) return 0;
    if (FXDevice == NumSoundCards) return 0;

    /* PS1: original read the VOC into the cache; here the sample goes to SPU RAM */
    if( sound_register(num) == 0 ) return 0;

    /* PS1: during play the sample is only registered: FX_Play* queues it and streams it in without a stall */
    if( sfx_async_ctx() ) { Sound[num].lock = 200; return 1; }

    if( sfxdesc[num].slot == 0 ) fx_sync_loads++;
    if( FX_LoadSample(&sfxdesc[num]) == 0 ) return 0;   /* PS1: lock only once the sample is resident */
    Sound[num].lock = 200;
    return 1;
}

int xyzsound(short num,short i,long x,long y,long z)
{
    if (ps1_audio_disabled) return -1;
    sfx_async_ctx();
    long sndist, cx, cy, cz, j,k;
    short pitche,pitchs,cs;
    int voice, sndang, ca, pitch;

//    if(num != 358) return 0;

    if( (unsigned short)num >= NUM_SOUNDS ||
        FXDevice == NumSoundCards ||
        ( (soundm[num]&8) && ud.lockout ) ||
        SoundToggle == 0 ||
        Sound[num].num > 3 ||
        FX_VoiceAvailable(soundpr[num]) == 0 ||
        (ps[myconnectindex].timebeforeexit > 0 && ps[myconnectindex].timebeforeexit <= 26*3) ||
        ps[myconnectindex].gm&MODE_MENU) return -1;

    if( soundm[num]&128 )
    {
        sound(num);
        return 0;
    }

    if( soundm[num]&4 )
    {
        if(VoiceToggle==0 || (ud.multimode > 1 && PN == APLAYER && sprite[i].yvel != screenpeek && ud.coop != 1) ) return -1;

        for(j=0;j<NUM_SOUNDS;j++)
          for(k=0;k<Sound[j].num;k++)
            if( (Sound[j].num > 0) && (soundm[j]&4) )
              return -1;
    }

    cx = ps[screenpeek].oposx;
    cy = ps[screenpeek].oposy;
    cz = ps[screenpeek].oposz;
    cs = ps[screenpeek].cursectnum;
    ca = ps[screenpeek].ang+ps[screenpeek].look_ang;

    sndist = FindDistance3D((cx-x),(cy-y),(cz-z)>>4);

    if( i >= 0 && (soundm[num]&16) == 0 && PN == MUSICANDSFX && SLT < 999 && (sector[SECT].lotag&0xff) < 9 )
        sndist = divscale14(sndist,(SHT+1));

    pitchs = soundps[num];
    pitche = soundpe[num];
    cx = klabs(pitche-pitchs);

    if(cx)
    {
        if( pitchs < pitche )
             pitch = pitchs + ( rand()%cx );
        else pitch = pitche + ( rand()%cx );
    }
    else pitch = pitchs;

    sndist += soundvo[num];
    if(sndist < 0) sndist = 0;
    if( sndist && PN != MUSICANDSFX && !cansee(cx,cy,cz-(24<<8),cs,SX,SY,SZ-(24<<8),SECT) )
        sndist += sndist>>5;

    switch(num)
    {
        case PIPEBOMB_EXPLODE:
        case LASERTRIP_EXPLODE:
        case RPG_EXPLODE:
            if(sndist > (6144) )
                sndist = 6144;
            if(sector[ps[screenpeek].cursectnum].lotag == 2)
                pitch -= 1024;
            break;
        default:
            if(sector[ps[screenpeek].cursectnum].lotag == 2 && (soundm[num]&4) == 0)
                pitch = -768;
            if( sndist > 31444 && PN != MUSICANDSFX)
                return -1;
            break;
    }


    if( Sound[num].num > 0 && PN != MUSICANDSFX )
    {
        if( SoundOwner[num][0].i == i ) stopsound(num);
        else if( Sound[num].num > 1 ) stopsound(num);
        else if( badguy(&sprite[i]) && sprite[i].extra <= 0 ) stopsound(num);
    }

    if( PN == APLAYER && sprite[i].yvel == screenpeek )
    {
        sndang = 0;
        sndist = 0;
    }
    else
    {
        sndang = 2048 + ca - getangle(cx-x,cy-y);
        sndang &= 2047;
    }

    if(Sound[num].ptr == 0) { if( loadsound(num) == 0 ) return 0; }
    else
    {
       if (Sound[num].lock < 200)
          Sound[num].lock = 200;
       else Sound[num].lock++;
    }

    if( soundm[num]&16 ) sndist = 0;

    if(sndist < ((255-LOUDESTVOLUME)<<6) )
        sndist = ((255-LOUDESTVOLUME)<<6);

    if( soundm[num]&1 )
    {
        unsigned short start;

        if(Sound[num].num > 0) return -1;

        start = 0; /* PS1: the whole sample loops (original: *(unsigned short *)(ptr+0x14) = VOC data offset) */

        voice = FX_PlayLoopedVOC( Sound[num].ptr, start, start + soundsiz[num],
                pitch,sndist>>6,sndist>>6,0,soundpr[num],num);
    }
    else
    {
        voice = FX_PlayVOC3D( Sound[ num ].ptr,pitch,sndang>>6,sndist>>6, soundpr[num], num );
    }

    if ( voice > FX_Ok )
    {
        SoundOwner[num][Sound[num].num].i = i;
        SoundOwner[num][Sound[num].num].voice = voice;
        Sound[num].num++;
        soundsplaying++;
    }
    else Sound[num].lock--;
    return (voice);
}

void sound(short num)
{
    if (ps1_audio_disabled) return;
    sfx_async_ctx();
    short pitch,pitche,pitchs,cx;
    int voice;
    long start;

    if ((unsigned short)num >= NUM_SOUNDS) return;   /* PS1: NUM_SOUNDS is the real v1.3D count, not 450 */
    if (FXDevice == NumSoundCards) return;
    if(SoundToggle==0) return;
    if(VoiceToggle==0 && (soundm[num]&4) ) return;
    if( (soundm[num]&8) && ud.lockout ) return;
    if(FX_VoiceAvailable(soundpr[num]) == 0) return;

    pitchs = soundps[num];
    pitche = soundpe[num];
    cx = klabs(pitche-pitchs);

    if(cx)
    {
        if( pitchs < pitche )
             pitch = pitchs + ( rand()%cx );
        else pitch = pitche + ( rand()%cx );
    }
    else pitch = pitchs;

    if(Sound[num].ptr == 0) { if( loadsound(num) == 0 ) return; }
    else
    {
       if (Sound[num].lock < 200)
          Sound[num].lock = 200;
       else Sound[num].lock++;
    }

    if( soundm[num]&1 )
    {
        start = 0; /* PS1: whole sample loops */
        voice = FX_PlayLoopedVOC( Sound[num].ptr, start, start + soundsiz[num],
                pitch,LOUDESTVOLUME,LOUDESTVOLUME,LOUDESTVOLUME,soundpr[num],num);
    }
    else
    {
        voice = FX_PlayVOC3D( Sound[ num ].ptr, pitch,0,255-LOUDESTVOLUME,soundpr[num], num );
    }

    if(voice > FX_Ok) return;
    Sound[num].lock--;
}

int spritesound(unsigned short num, short i)
{
    if(num >= NUM_SOUNDS) return -1;
    return xyzsound(num,i,SX,SY,SZ);
}

void stopsound(short num)
{
    if((unsigned short)num >= NUM_SOUNDS) return;
    if(Sound[num].num > 0)
    {
        FX_StopSound(SoundOwner[num][Sound[num].num-1].voice);
        testcallback(num);
    }
}

void stopenvsound(short num,short i)
{
    short j, k;

    if((unsigned short)num >= NUM_SOUNDS) return;
    if(Sound[num].num > 0)
    {
        k = Sound[num].num;
        for(j=0;j<k;j++)
           if(SoundOwner[num][j].i == i)
        {
            FX_StopSound(SoundOwner[num][j].voice);
            break;
        }
    }
}

void pan3dsound(void)
{
    long sndist, sx, sy, sz, cx, cy, cz;
    short sndang,ca,j,k,i,cs;
    long left;

    numenvsnds = 0;

    if(soundsplaying <= 0) return;   /* PS1: nothing is playing: skip the scan of all NUM_SOUNDS slots */
    left = soundsplaying;

    if(ud.camerasprite == -1)
    {
        cx = ps[screenpeek].oposx;
        cy = ps[screenpeek].oposy;
        cz = ps[screenpeek].oposz;
        cs = ps[screenpeek].cursectnum;
        ca = ps[screenpeek].ang+ps[screenpeek].look_ang;
    }
    else
    {
        cx = sprite[ud.camerasprite].x;
        cy = sprite[ud.camerasprite].y;
        cz = sprite[ud.camerasprite].z;
        cs = sprite[ud.camerasprite].sectnum;
        ca = sprite[ud.camerasprite].ang;
    }

    for(j=0;j<NUM_SOUNDS && left > 0;j++) for(left-=Sound[j].num,k=0;k<Sound[j].num;k++)
    {
        i = SoundOwner[j][k].i;

        sx = sprite[i].x;
        sy = sprite[i].y;
        sz = sprite[i].z;

        if( PN == APLAYER && sprite[i].yvel == screenpeek)
        {
            sndang = 0;
            sndist = 0;
        }
        else
        {
            sndang = 2048 + ca - getangle(cx-sx,cy-sy);
            sndang &= 2047;
            sndist = FindDistance3D((cx-sx),(cy-sy),(cz-sz)>>4);
            if( i >= 0 && (soundm[j]&16) == 0 && PN == MUSICANDSFX && SLT < 999 && (sector[SECT].lotag&0xff) < 9 )
                sndist = divscale14(sndist,(SHT+1));
        }

        sndist += soundvo[j];
        if(sndist < 0) sndist = 0;

        if( sndist && PN != MUSICANDSFX && !cansee(cx,cy,cz-(24<<8),cs,sx,sy,sz-(24<<8),SECT) )
            sndist += sndist>>5;

        if(PN == MUSICANDSFX && SLT < 999)
            numenvsnds++;

        switch(j)
        {
            case PIPEBOMB_EXPLODE:
            case LASERTRIP_EXPLODE:
            case RPG_EXPLODE:
                if(sndist > (6144)) sndist = (6144);
                break;
            default:
                if( sndist > 31444 && PN != MUSICANDSFX)
                {
                    stopsound(j);
                    continue;
                }
        }

        if(Sound[j].ptr == 0 && loadsound(j) == 0 ) continue;
        if( soundm[j]&16 ) sndist = 0;

        if(sndist < ((255-LOUDESTVOLUME)<<6) )
            sndist = ((255-LOUDESTVOLUME)<<6);

        FX_Pan3D(SoundOwner[j][k].voice,sndang>>6,sndist>>6);
    }
}

void TestCallBack(long num)
{
    short tempi,tempj,tempk;

        if(num < 0)
        {
            if(lumplockbyte[-num] >= 200)
                lumplockbyte[-num]--;
            return;
        }

        tempk = Sound[num].num;

        if(tempk > 0)
        {
            if( (soundm[num]&16) == 0)
                for(tempj=0;tempj<tempk;tempj++)
            {
                tempi = SoundOwner[num][tempj].i;
                if(sprite[tempi].picnum == MUSICANDSFX && sector[sprite[tempi].sectnum].lotag < 3 && sprite[tempi].lotag < 999)
                {
                    hittype[tempi].temp_data[0] = 0;
                    if( (tempj + 1) < tempk )
                    {
                        SoundOwner[num][tempj].voice = SoundOwner[num][tempk-1].voice;
                        SoundOwner[num][tempj].i     = SoundOwner[num][tempk-1].i;
                    }
                    break;
                }
            }

            Sound[num].num--;
            soundsplaying--;
            SoundOwner[num][tempk-1].i = -1;
        }

        Sound[num].lock--;
}

void clearsoundlocks(void)
{
    long i;

    for(i=0;i<NUM_SOUNDS;i++)
        if(Sound[i].lock >= 200)
            Sound[i].lock = 199;

    for(i=0;i<11;i++)
        if(lumplockbyte[i] >= 200)
            lumplockbyte[i] = 199;
}


/* PS1: once per frame from the main loop: voices that finished by themselves are reported to
   TestCallBack() (the SPU has no mixing thread/interrupt to do it). */
#ifdef PS1_PROF
extern void fx_debug(void);
extern void music_debug(void);
#endif
void audio_update(void)
{
    if (ps1_audio_disabled) return;
    fx_update();
#ifdef PS1_PROF
    { static int n; if (++n % 600 == 0) { fx_debug(); music_debug(); dbg("PROF sfx: preload calls %d\n", sfx_preloaded); } }
#endif
}
