//
// The Eternity Engine
// Copyright (C) 2025 James Haley, Stephen McGranahan, et al.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see http://www.gnu.org/licenses/
//
//------------------------------------------------------------------------------
//
// Purpose: Tracers and path traversal, moved here from p_map.c and p_maputl.c.
// Authors: James Haley, Stephen McGranahan, Ioan Chera, Max Waine,
//  Simone Ivanish
//

#include "z_zone.h"

#include "cam_common.h"
#include "cam_sight.h"
#include "d_gi.h"
#include "doomstat.h"
#include "e_exdata.h"
#include "e_puff.h"
#include "metaapi.h"
#include "m_utils.h"
#include "p_map.h"
#include "p_maputl.h"
#include "p_mobj.h"
#include "p_inter.h"
#include "p_portal.h" // ioanch 20160113
#include "p_portalblockmap.h"
#include "p_setup.h"
#include "p_skin.h"
#include "p_slopes.h"
#include "p_spec.h"
#include "polyobj.h"
#include "r_defs.h"
#include "r_main.h"
#include "r_sky.h"
#include "r_state.h"
#include "r_pcheck.h"
#include "s_sound.h"

static constexpr int RECURSION_LIMIT = 64;

// Globals
linetracer_t trace;

//=============================================================================
//
// Aiming
//

//
// Check if available for shooting at all
//
bool P_CheckThingAimAvailability(const Mobj *th, const Mobj *source, bool aimflagsmask)
{
    if(th == source)
        return false; // can't shoot self

    if(!(th->flags & MF_SHOOTABLE) || (th->flags5 & MF5_NOTAUTOAIMED) != 0)
        return false; // corpse or something, or cannot be autoaimed

    // VANILLA_HERETIC: the pods have LOWAIMPRIO so reject hitting them
    if(vanilla_heretic && th->flags4 & MF4_LOWAIMPRIO)
        return false;

    // killough 7/19/98, 8/2/98:
    // friends don't aim at friends (except players), at least not first
    // ioanch: also avoid aiming for LOWAIMPRIO things
    unsigned sourceFlags = source ? source->flags : 0;
    if(aimflagsmask && ((th->flags & sourceFlags & MF_FRIEND && !th->player) || th->flags4 & MF4_LOWAIMPRIO))
    {
        return false;
    }
    return true;
}

//
// Check if a thing can be aimed, based on slopes
//
bool P_CheckThingAimSlopes(const Mobj *th, fixed_t origindist, fixed_t infrac, linetracer_t &atrace)
{
    // check angles to see if the thing can be aimed at
    fixed_t dist          = origindist + FixedMul(atrace.attackrange, infrac);
    fixed_t thingtopslope = FixedDiv(th->z + th->height - atrace.z, dist);

    if(thingtopslope < atrace.bottomslope)
        return false; // shot over the thing

    fixed_t thingbottomslope = FixedDiv(th->z - atrace.z, dist);

    if(thingbottomslope > atrace.topslope)
        return false; // shot under the thing

    // this thing can be hit!
    if(thingtopslope > atrace.topslope)
        thingtopslope = atrace.topslope;

    if(thingbottomslope < atrace.bottomslope)
        thingbottomslope = atrace.bottomslope;

    atrace.aimslope = (thingtopslope + thingbottomslope) / 2;

    return true; // don't go any further
}

//
// Aim traverse
//
static bool PTR_AimTraverse(intercept_t *in, void *context, const divline_t &tracedl)
{
    fixed_t slope, dist;

    if(in->isaline)
    {
        line_t *li = in->d.line;

        // haleyjd 04/30/11: added 'block everything' lines
        if(!(li->flags & ML_TWOSIDED) || (li->extflags & EX_ML_BLOCKALL))
            return false; // stop

        // Crosses a two sided line.
        // A two sided line will restrict the possible target ranges.
        v2fixed_t edgepos = tracedl.v + tracedl.dv.fixedMul(in->frac);
        clip.open         = P_LineOpening(li, nullptr, &edgepos);

        if(clip.open.height.floor >= clip.open.height.ceiling)
            return false;

        dist = FixedMul(trace.attackrange, in->frac);

        const sector_t *const frontsector = Polyobj_IsLine(*li) ? R_PointInSubsector(edgepos)->sector : li->frontsector;
        const sector_t *const backsector  = Polyobj_IsLine(*li) ? frontsector : li->backsector;
        // IMPORTANT: no portals here, no 1sportalline or edgepos2

        if(frontsector->srf.floor.getZAt(edgepos) != backsector->srf.floor.getZAt(edgepos))
        {
            slope = FixedDiv(clip.open.height.floor - trace.z, dist);
            if(slope > trace.bottomslope)
                trace.bottomslope = slope;
        }

        if(frontsector->srf.ceiling.getZAt(edgepos) != backsector->srf.ceiling.getZAt(edgepos))
        {
            slope = FixedDiv(clip.open.height.ceiling - trace.z, dist);
            if(slope < trace.topslope)
                trace.topslope = slope;
        }

        if(trace.topslope <= trace.bottomslope)
            return false; // stop

        return true; // shot continues
    }
    else
    {
        // shoot a thing
        Mobj *th = in->d.thing;

        if(!P_CheckThingAimAvailability(th, trace.thing, trace.aimflagsmask))
            return true;
        if(!P_CheckThingAimSlopes(th, 0, in->frac, trace))
            return true;

        P_SetTarget(&clip.linetarget, th);
        return false; // don't go any further
    }
}

//
// P_AimLineAttack
//
// killough 8/2/98: add mask parameter, which, if set to MF_FRIEND,
// makes autoaiming skip past friends.
//
fixed_t P_AimLineAttack(Mobj *t1, angle_t angle, fixed_t distance, bool mask)
{
    // ioanch 20151231: use new portal code
    if(full_demo_version >= make_full_version(340, 47) && useportalgroups)
    {
        P_ClearTarget(clip.linetarget);
        trace.attackrange = distance; // this needs to be set because P_SpawnPuff
                                      // depends on it
        Mobj   *linetarget = clip.linetarget;
        fixed_t result     = CAM_AimLineAttack(t1, angle, distance, mask, &linetarget);
        P_SetTarget(&clip.linetarget, linetarget);
        return result;
    }

    fixed_t x2, y2;
    fixed_t lookslope = 0;
    fixed_t pitch     = 0;

    angle       >>= ANGLETOFINESHIFT;
    trace.thing   = t1;

    v3fixed_t coords = t1 ? v3fixed_t{ t1->x, t1->y, t1->z + (t1->height >> 1) } : v3fixed_t{};

    x2      = coords.x + (distance >> FRACBITS) * (trace.cos = finecosine[angle]);
    y2      = coords.y + (distance >> FRACBITS) * (trace.sin = finesine[angle]);
    trace.z = coords.z + 8 * FRACUNIT;

    // haleyjd 10/08/06: this should be gotten from t1->player, not
    // players[displayplayer]. Also, if it's zero, use the old
    // code in all cases to avoid roundoff error.
    if(t1 && t1->player)
        pitch = t1->player->pitch;

    // can't shoot outside view angles

    if(pitch == 0 || demo_version < 333)
    {
        trace.topslope    = DEFAULT_AIM_SLOPE;
        trace.bottomslope = -DEFAULT_AIM_SLOPE;
    }
    else
    {
        // haleyjd 04/05/05: use proper slope range for look slope
        fixed_t topangle, bottomangle;

        lookslope = finetangent[(ANG90 - pitch) >> ANGLETOFINESHIFT];

        topangle    = pitch - ANGLE_1 * AUTOAIM_PITCH_DEGREES;
        bottomangle = pitch + ANGLE_1 * AUTOAIM_PITCH_DEGREES;

        trace.topslope    = finetangent[(ANG90 - topangle) >> ANGLETOFINESHIFT];
        trace.bottomslope = finetangent[(ANG90 - bottomangle) >> ANGLETOFINESHIFT];
    }

    trace.attackrange = distance;
    P_ClearTarget(clip.linetarget);

    // killough 8/2/98: prevent friends from aiming at friends
    trace.aimflagsmask = mask;

    P_PathTraverse({ coords.x, coords.y }, { x2, y2 }, PT_ADDLINES | PT_ADDTHINGS | PT_COMPATIBILITY, PTR_AimTraverse);

    return clip.linetarget ? trace.aimslope : lookslope;
}

//=============================================================================
//
// Shooting
//

// trace.thing vs context.params.thing
// trace.attackrange vs context.params.attackrange
// trace.z vs context.state.z
// trace.aimslope vs context.params.aimslope
// trace.attackrange vs context.params.attackrange + context.state.origindist
// trace.dl vs trace
// puffidx vs context.params.puffidx
// trace.la_damage vs context.params.damage

bool P_ShootThing(const intercept_t *in, Mobj *shooter, fixed_t attackrange_local, fixed_t sourcez, fixed_t aimslope,
                  fixed_t attackrange_total, const divline_t &dl, size_t puffidx, int damage)
{
    Mobj *th = in->d.thing;

    if(th == shooter)
        return true; // can't shoot self

    if(!(th->flags & MF_SHOOTABLE))
        return true; // corpse or something

    // haleyjd: don't let players use melee attacks on ghosts
    if((th->flags3 & MF3_GHOST) && shooter->player && shooter->player->readyweapon->flags & WPF_NOHITGHOSTS)
    {
        return true;
    }

    // check angles to see if the thing can be aimed at
    fixed_t dist             = FixedMul(attackrange_local, in->frac);
    fixed_t thingtopslope    = FixedDiv(th->z + th->height - sourcez, dist);
    fixed_t thingbottomslope = FixedDiv(th->z - sourcez, dist);

    if(thingtopslope < aimslope)
        return true; // shot over the thing

    if(thingbottomslope > aimslope)
        return true; // shot under the thing

    // hit thing
    // position a bit closer
    fixed_t frac = in->frac - FixedDiv(10 * FRACUNIT, attackrange_total);
    fixed_t x    = dl.x + FixedMul(dl.dx, frac);
    fixed_t y    = dl.y + FixedMul(dl.dy, frac);
    fixed_t z    = sourcez + FixedMul(aimslope, FixedMul(frac, attackrange_local));

    // Spawn bullet puffs or blood spots, depending on target type
    // haleyjd: and status flags!
    const MetaTable *pufftype = E_PuffForIndex(puffidx);

    Mobj   *puffmobj  = nullptr;
    angle_t puffangle = P_PointToAngle(0, 0, dl.dx, dl.dy) - ANG180;
    if(th->flags & MF_NOBLOOD || th->flags2 & (MF2_INVULNERABLE | MF2_DORMANT))
    {
        puffmobj = P_SpawnPuff(x, y, z, puffangle, 2, true, shooter, pufftype, th);
    }
    else
    {
        // Need to have a separate bool for checking, if puff is only particles,
        // but no mobj.
        bool showpuff = false;
        if(pufftype && pufftype->getInt(keyPuffPuffOnActors, 0))
        {
            puffmobj = P_SpawnPuff(x, y, z, puffangle, 2, true, shooter, pufftype, th);
            showpuff = true;
        }

        bool bloodless =
            pufftype &&
            ((puffmobj && puffmobj->flags4 & MF4_BLOODLESSIMPACT && pufftype->getInt(keyPuffLocalThrust, 0)) ||
             pufftype->getInt(keyPuffBloodless, 0));

        // If we have puff, only spawn blood 75% of the time.
        // avoid calling P_Random if bloodchance is 100%
        if(!bloodless && (!showpuff || P_Random(pr_puffblood) < 192))
            BloodSpawner(th, x, y, z, damage, dl, shooter).spawn(BLOOD_SHOT);
    }

    if(damage)
    {
        P_DamageMobj(th, pufftype && puffmobj && pufftype->getInt(keyPuffLocalThrust, 0) ? puffmobj : shooter, shooter,
                     damage, shooter->info->mod);
    }

    // don't go any further
    return false;
}

//
// P_shootThing
//
// haleyjd: shared code for shooting an Mobj
//
inline static bool P_shootThing(intercept_t *in, size_t puffidx)
{
    return P_ShootThing(in, trace.thing, trace.attackrange, trace.z, trace.aimslope, trace.attackrange, trace.dl,
                        puffidx, trace.la_damage);
}

//
// PTR_ShootTraverseVanilla
//
// Compatibility codepath for shot traversal.
//
static bool PTR_ShootTraverseVanilla(intercept_t *in, void *context, const divline_t &tracedl)
{
    fixed_t x, y, z, frac;
    auto    puffidx = *static_cast<size_t *>(context);

    if(in->isaline)
    {
        line_t *li = in->d.line;

        // haleyjd 03/13/05: move up point on line side check to here
        int lineside = P_PointOnLineSide(trace.thing->x, trace.thing->y, li);

        if(li->special)
            P_ShootSpecialLine(trace.thing, li, lineside);

        if(li->flags & ML_TWOSIDED)
        {
            // NOTE: no polyobjects in vanilla, no worry there. No Hexen demo support either.
            clip.open    = P_LineOpening(li, nullptr);
            fixed_t dist = FixedMul(trace.attackrange, in->frac);
            fixed_t slope;

            // killough 11/98: simplify
            // printz: don't worry about 3dmidtex polyobjects behind portals here, demo version is <406
            if((li->frontsector->srf.floor.height == li->backsector->srf.floor.height ||
                (slope = FixedDiv(clip.open.height.floor - trace.z, dist)) <= trace.aimslope) &&
               (li->frontsector->srf.ceiling.height == li->backsector->srf.ceiling.height ||
                (slope = FixedDiv(clip.open.height.ceiling - trace.z, dist)) >= trace.aimslope))
            {
                // shot continues
                return true;
            }
        }

        // hit line
        // position a bit closer
        frac = in->frac - FixedDiv(4 * FRACUNIT, trace.attackrange);
        x    = tracedl.x + FixedMul(tracedl.dx, frac);
        y    = tracedl.y + FixedMul(tracedl.dy, frac);
        z    = trace.z + FixedMul(trace.aimslope, FixedMul(frac, trace.attackrange));

        if(R_IsSkyFlat(li->frontsector->srf.ceiling.pic))
        {
            // don't shoot the sky!
            if(z > li->frontsector->srf.ceiling.height)
                return false;

            // it's a sky hack wall
            // fix bullet eaters -- killough
            if(li->backsector && R_IsSkyFlat(li->backsector->srf.ceiling.pic))
            {
                if(demo_compatibility || li->backsector->srf.ceiling.height < z)
                    return false;
            }
        }

        // Spawn bullet puffs.
        P_SpawnPuff(x, y, z, P_PointToAngle(0, 0, li->dx, li->dy) - ANG90, 2, true, trace.thing,
                    E_PuffForIndex(puffidx));

        // don't go any further
        return false;
    }
    else
        return P_shootThing(in, puffidx);
}

//
// P_Shoot2SLine
//
// haleyjd 03/13/05: This code checks to see if a bullet is passing
// a two-sided line, isolated out of PTR_ShootTraverse below to keep it
// from becoming too messy. There was a problem with DOOM assuming that
// a bullet had nothing to hit when crossing a 2S line with the same
// floor and ceiling heights on both sides of it, causing line specials
// to be activated inappropriately.
//
// When running with plane shooting, we must ignore the floor/ceiling
// sameness checks and only consider the true position of the bullet
// with respect to the line opening.
//
// Returns true if PTR_ShootTraverse should exit, and false otherwise.
//
static bool P_Shoot2SLine(line_t *li, int side, fixed_t dist)
{
    // haleyjd: when allowing planes to be shot, we do not care if
    // the sector heights are the same; we must check against the
    // line opening, otherwise lines behind the plane will be activated.
    bool floorsame, ceilingsame;

    // NOTE: MLI_1SPORTALLINE won't be reached here, this is not portal-aware code
    bool becomp = (demo_version < 333 || getComp(comp_planeshoot));
    if(Polyobj_IsLine(*li))
        floorsame = ceilingsame = becomp;
    else
    {
        sector_t *fs = li->frontsector;
        sector_t *bs = li->backsector;

        if(fs->srf.floor.slope || bs->srf.floor.slope) // don't support this in case of slopes
            floorsame = false;
        else
            floorsame = becomp && P_SlopesEqual(fs, bs, surf_floor);

        if(fs->srf.ceiling.slope || bs->srf.ceiling.slope)
            ceilingsame = false;
        else
            ceilingsame = becomp && P_SlopesEqual(fs, bs, surf_ceil);
    }

    if((floorsame || FixedDiv(clip.open.height.floor - trace.z, dist) <= trace.aimslope) &&
       (ceilingsame || FixedDiv(clip.open.height.ceiling - trace.z, dist) >= trace.aimslope))
    {
        if(li->special)
            P_ShootSpecialLine(trace.thing, li, side);

        return true; // shot continues
    }

    return false;
}

//
// P_ShotCheck2SLine
//
// Routine to handle the crossing of a 2S line by a shot tracer.
// Returns true if PTR_ShootTraverse should return.
//
static bool P_ShotCheck2SLine(intercept_t *in, line_t *li, int lineside, v2fixed_t edgepos)
{
    fixed_t dist;
    bool    ret = false;

    // haleyjd 04/30/11: block-everything lines stop bullets
    if(li->extflags & EX_ML_BLOCKALL)
        return false;

    if(li->flags & ML_TWOSIDED)
    {
        // crosses a two sided (really 2s) line
        clip.open = P_LineOpening(li, nullptr, &edgepos);

        dist = FixedMul(trace.attackrange, in->frac);

        // killough 11/98: simplify
        // haleyjd 03/13/05: fixed bug that activates 2S line specials
        // when shots hit the floor
        if(P_Shoot2SLine(li, lineside, dist))
            ret = true;
    }

    return ret;
}

//
// Check if the hitscan is hitting a sector plane
//
bool P_CheckShootPlane(const sector_t &sidesector, fixed_t origx, fixed_t origy, fixed_t origz, fixed_t aimslope,
                       v2fixed_t prevedgepos, fixed_t prevfrac, fixed_t attackrange, fixed_t shootcos, fixed_t shootsin,
                       fixed_t &x, fixed_t &y, fixed_t &z, bool &hitplane, int &updown)
{
    for(surf_e surf : SURFS)
    {
        const surface_t &surface   = sidesector.srf[surf];
        fixed_t          curslopez = surface.getZAt(x, y);
        if(isOuter(surf, z, curslopez))
        {
            // Check first against the sky
            bool skycheck = surf == surf_ceil ? !!(sidesector.intflags & SIF_SKY) : R_IsSkyFlat(surface.pic);

            if(skycheck || R_IsSkyLikePortalSurface(surface))
                return false;

            if(surface.slope)
            {
                fixed_t prevslopez = surface.getZAt(prevedgepos);
                fixed_t prevtracez = origz + FixedMul(aimslope, FixedMul(prevfrac, attackrange));
                // And we have the surface height at the destination and the current z
                fixed_t curdeltaz  = curslopez - z;           // current z should be below slope
                fixed_t prevdeltaz = prevtracez - prevslopez; // previous z is above slope

                // If they're of opposite signs, we're in a wrong situation, so just end
                if((curdeltaz ^ prevdeltaz) < 0)
                    return false;

                v2fixed_t intersection =
                    prevedgepos +
                    (v2fixed_t{ x, y } - prevedgepos).fixedMul(FixedDiv(prevdeltaz, prevdeltaz + curdeltaz));
                x = intersection.x;
                y = intersection.y;
                z = surface.getZAt(intersection);
            }
            else
            {
                fixed_t pfrac = FixedDiv(surface.height - origz, aimslope);

                if(demo_version < 333)
                {
                    // no slopes here
                    fixed_t zdiff  = FixedDiv(D_abs(z - surface.height), D_abs(z - origz));
                    x             += FixedMul(origx - x, zdiff);
                    y             += FixedMul(origy - y, zdiff);
                }
                else
                {
                    x = origx + FixedMul(shootcos, pfrac);
                    y = origy + FixedMul(shootsin, pfrac);
                }
                z = surface.height;
            }

            hitplane = true;
            updown   = surf == surf_floor ? 0 : 1;
            break;
        }
    }

    return true;
}

//
// Shoot-traverse context
//
struct shoottraverse_t
{
    size_t    puffidx;
    v2fixed_t prevedgepos;
    fixed_t   prevfrac;
};

//
// Check whether the line attack is hitting a sky hack linedef
//
bool P_CheckShootSkyHack(const line_t &li, fixed_t x, fixed_t y, fixed_t z)
{
    // don't shoot the sky
    // don't shoot ceiling portals either
    const sector_t *frontsector = Polyobj_IsLine(li) ? R_PointInSubsector(x, y)->sector : li.frontsector;
    if(R_IsSkyFlat(frontsector->srf.ceiling.pic) || frontsector->srf.ceiling.portal)
    {
        // don't shoot the sky!
        if(z > frontsector->srf.ceiling.getZAt(x, y))
            return false;

        // it's a sky hack wall
        // fix bullet eaters -- killough
        const sector_t *backsector;
        if(Polyobj_IsLine(li))
        {
            if(li.intflags & MLI_1SPORTALLINE && li.beyondportalline)
                backsector = li.beyondportalline->frontsector;
            else
                backsector = frontsector;
        }
        else
            backsector = li.backsector;
        if(backsector && R_IsSkyFlat(backsector->srf.ceiling.pic))
        {
            if(backsector->srf.ceiling.getZAt(x, y) < z)
                return false;
        }
    }
    return true;
}

//
// Checks if the line attack hits an edge portal without anchor
//
bool P_CheckShootSkyLikeEdgePortal(const line_t &li, v2fixed_t edgepos, fixed_t z)
{
    // Applicable neither to two-sided polyobject lines, nor to portal lines (no backsector to give edge portal)
    if(Polyobj_IsLine(li))
        return true;
    fixed_t frontceilingz = li.frontsector->srf.ceiling.getZAt(edgepos);
    fixed_t frontfloorz   = li.frontsector->srf.floor.getZAt(edgepos);
    fixed_t backceilingz  = li.backsector ? li.backsector->srf.ceiling.getZAt(edgepos) : 0;
    fixed_t backfloorz    = li.backsector ? li.backsector->srf.floor.getZAt(edgepos) : 0;

    if(demo_version >= 342 && li.backsector &&
       ((li.extflags & EX_ML_UPPERPORTAL && backceilingz < frontceilingz && backceilingz < z &&
         R_IsSkyLikePortalSurface(li.backsector->srf.ceiling)) ||
        (li.extflags & EX_ML_LOWERPORTAL && backfloorz > frontfloorz && backfloorz > z &&
         R_IsSkyLikePortalSurface(li.backsector->srf.floor))))
    {
        return false;
    }
    return true;
}

//
// PTR_ShootTraverse
//
// haleyjd 11/21/01: fixed by SoM to allow bullets to puff on the
// floors and ceilings rather than along the line which they actually
// intersected far below or above the ceiling.
//
static bool PTR_ShootTraverse(intercept_t *in, void *vcontext, const divline_t &tracedl)
{
    auto   context = static_cast<shoottraverse_t *>(vcontext);
    size_t puffidx = context->puffidx;
    if(in->isaline)
    {
        line_t *li = in->d.line;

        // haleyjd 03/13/05: move up point on line side check to here
        int lineside = P_PointOnLineSide(trace.thing->x, trace.thing->y, li);

        // SoM: Shouldn't be called until A: we know the bullet passed or
        // B: We know it didn't hit a plane first
        // if(li->special && (demo_version < 329 || comp[comp_planeshoot]))
        //   P_ShootSpecialLine(shootthing, li, lineside);

        v2fixed_t edgepos = tracedl.v + tracedl.dv.fixedMul(in->frac);

        if(P_ShotCheck2SLine(in, li, lineside, edgepos))
        {
            context->prevedgepos = edgepos;
            context->prevfrac    = in->frac;
            return true;
        }

        // hit line
        // position a bit closer
        fixed_t frac = in->frac - FixedDiv(4 * FRACUNIT, trace.attackrange);
        fixed_t x    = tracedl.x + FixedMul(tracedl.dx, frac);
        fixed_t y    = tracedl.y + FixedMul(tracedl.dy, frac);
        fixed_t z    = trace.z + FixedMul(trace.aimslope, FixedMul(frac, trace.attackrange));

        // SoM: Check for collision with a plane.
        sector_t *sidesector;
        if(Polyobj_IsLine(*li))
            sidesector = R_PointInSubsector(edgepos)->sector;
        else
            sidesector = lineside ? li->backsector : li->frontsector;
        bool hitplane = false;
        int  updown   = 2;

        // SoM: If we are in no-clip and are shooting on the backside of a
        // 1s line, don't crash!
        if(sidesector && !getComp(comp_planeshoot))
        {
            if(!P_CheckShootPlane(*sidesector, tracedl.x, tracedl.y, trace.z, trace.aimslope, context->prevedgepos,
                                  context->prevfrac, trace.attackrange, trace.cos, trace.sin, x, y, z, hitplane,
                                  updown))
            {
                return false;
            }
        }

        if(!hitplane && li->special)
            P_ShootSpecialLine(trace.thing, li, lineside);

        if(!P_CheckShootSkyHack(*li, x, y, z))
            return false;

        if(!P_CheckShootSkyLikeEdgePortal(*li, edgepos, z))
            return false;

        // don't shoot portal lines
        if(demo_version >= 342)
        {
            if(!hitplane && !li->backsector && R_IsSkyWall(*li))
                return false;
        }
        else if(!hitplane && li->portal)
            return false;

        // Spawn bullet puffs.
        P_SpawnPuff(x, y, z, P_PointToAngle(0, 0, li->dx, li->dy) - ANG90, updown, true, trace.thing,
                    E_PuffForIndex(puffidx));

        // don't go any further
        return false;
    }
    else
        return P_shootThing(in, puffidx);
}

//
// P_LineAttack
//
// If damage == 0, it is just a test trace that will leave linetarget set.
//
void P_LineAttack(Mobj *t1, angle_t angle, fixed_t distance, fixed_t slope, int damage, const char *pufftype)
{
    size_t puffidx =
        estrempty(pufftype) ? MetaTable::IndexForKey(GameModeInfo->puffType) : MetaTable::IndexForKey(pufftype);

    // ioanch 20151231: use new portal code
    if(full_demo_version >= make_full_version(340, 47) && useportalgroups)
    {
        trace.attackrange = distance; // this needs to be set because P_SpawnPuff
                                      // depends on it
        CAM_LineAttack(t1, angle, distance, slope, damage, puffidx);
        return;
    }

    fixed_t     x2, y2;
    traverser_t trav;

    angle           >>= ANGLETOFINESHIFT;
    trace.thing       = t1;
    trace.la_damage   = damage;
    x2                = t1->x + (distance >> FRACBITS) * (trace.cos = finecosine[angle]);
    y2                = t1->y + (distance >> FRACBITS) * (trace.sin = finesine[angle]);

    trace.z           = t1->z - t1->floorclip + (t1->height >> 1) + (t1->info->bulletzoffset);
    trace.attackrange = distance;
    trace.aimslope    = slope;

    if(demo_version < 329)
        trav = PTR_ShootTraverseVanilla;
    else
        trav = PTR_ShootTraverse;

    shoottraverse_t context = {};
    context.puffidx         = puffidx;
    context.prevfrac        = 0;
    context.prevedgepos     = { t1->x, t1->y };

    P_PathTraverse({ t1->x, t1->y }, { x2, y2 }, PT_ADDLINES | PT_ADDTHINGS | PT_COMPATIBILITY, trav, &context);
}

//=============================================================================
//
// Use Lines
//

struct UseContext
{
    Mobj     *thing;
    v2fixed_t shiftedthingpos;
    v2fixed_t portalpos;
    fixed_t   attackrange;
    bool      compat;
    bool      portalhit;
    int       groupid;
};

static bool PTR_UseTraverse(intercept_t *in, void *vcontext, const divline_t &tracedl)
{
    auto    context = static_cast<UseContext *>(vcontext);
    line_t &li      = *in->d.line;

    // IMPORTANT: keep reference to trace.thing, not copy of pointer
    Mobj *&thing = context->compat ? trace.thing : context->thing;

    // ioanch 20160131: don't treat passable lines as portals; another code path
    // will use them.
    if(li.special && (context->compat || !(li.pflags & PS_PASSABLE)))
    {
        v2fixed_t sidepos;
        if(context->compat)
        {
            const linkoffset_t *link = P_GetLinkOffset(thing->groupid, li.frontsector->groupid);
            sidepos.x                = thing->x + link->x;
            sidepos.y                = thing->y + link->y;
        }
        else
        {
            sidepos = context->shiftedthingpos;
        }
        auto sidefunc = context->compat ? P_PointOnLineSide : P_PointOnLineSidePrecise;
        P_UseSpecialLine(thing, &li, sidefunc(sidepos.x, sidepos.y, &li) == 1);

        // WAS can't use for than one special line in a row
        // jff 3/21/98 NOW multiple use allowed with enabling line flag
        return (!demo_compatibility && li.flags & ML_PASSUSE);
    }

    tracelineopening_t lo = {};
    if(li.extflags & EX_ML_BLOCKALL) // haleyjd 04/30/11
    {
        if(context->compat)
            clip.open.range = 0;
        else
            lo.openrange = 0;
    }
    else
    {
        if(context->compat)
            clip.open = P_LineOpening(in->d.line, nullptr);
        else
            lo.calculate(&li);
    }

    const fixed_t range = context->compat ? clip.open.range : lo.openrange;
    if(range <= 0)
    {
        // can't use through a wall
        if(strcasecmp(thing->player->skin->sounds[sk_noway], "none"))
            S_StartSound(thing, GameModeInfo->playerSounds[sk_noway]);
        return false;
    }
    if(context->compat)
        return true;
    // ioanch 20160131: opportunity to pass through portals
    const portal_t *portal = nullptr;
    if(li.pflags & PS_PASSABLE)
        portal = li.portal;
    else if(li.extflags & EX_ML_LOWERPORTAL && li.backsector && li.backsector->srf.floor.pflags & PS_PASSABLE)
        portal = li.backsector->srf.floor.portal;
    if(!portal || P_PointOnLineSidePrecise(tracedl.x, tracedl.y, &li) != 0 || in->frac <= 0)
        return true; // not a special line, but keep checking

    // got a portal
    const int newfromid = portal->data.link.toid;
    if(newfromid == context->groupid)
        return true;

    context->portalhit          = true;
    context->attackrange       -= FixedMul(context->attackrange, in->frac);
    context->groupid            = newfromid;
    context->portalpos.x        = tracedl.x + FixedMul(tracedl.dx, in->frac) + portal->data.link.delta.x;
    context->portalpos.y        = tracedl.y + FixedMul(tracedl.dy, in->frac) + portal->data.link.delta.y;
    context->shiftedthingpos.x += portal->data.link.delta.x;
    context->shiftedthingpos.y += portal->data.link.delta.y;

    return false;
}

//
// PTR_NoWayTraverse
//
// Returns false if a "oof" sound should be made because of a blocking
// linedef. Makes 2s middles which are impassable, as well as 2s uppers
// and lowers which block the player, cause the sound effect when the
// player tries to activate them. Specials are excluded, although it is
// assumed that all special linedefs within reach have been considered
// and rejected already (see P_UseLines).
//
// by Lee Killough
//
static bool PTR_NoWayTraverse(intercept_t *in, void *vcontext, const divline_t &)
{
    auto    context = static_cast<const UseContext *>(vcontext);
    line_t *ld      = in->d.line; // This linedef

    if(ld->special) // Ignore specials
        return true;

    if(ld->flags & ML_BLOCKING) // Always blocking
        return false;

    // Find openings
    tracelineopening_t lo = {};
    if(context->compat)
        clip.open = P_LineOpening(ld, nullptr);
    else
    {
        lo.calculate(ld);
    }

    if(context->compat)
    {
        return clip.open.range > 0 &&                                            // Open
               clip.open.height.floor <= trace.thing->z + STEPSIZE &&            // Can be stepped
               clip.open.height.ceiling >= trace.thing->z + trace.thing->height; // Head can be entered
    }
    else
    {
        return lo.openrange > 0 && lo.open.floor <= context->thing->z + STEPSIZE &&
               lo.open.ceiling >= context->thing->z + context->thing->height;
    }
}

//
// P_UseLines
//
// Looks for special lines in front of the player to activate.
//
void P_UseLines(player_t *player)
{
    UseContext context = {};
    context.compat     = !gMapHasLinePortals || full_demo_version < make_full_version(340, 48);

    fixed_t x1, y1, x2, y2;

    if(context.compat)
        trace.thing = player->mo;
    else
        context.thing = player->mo;
    context.groupid           = player->mo->groupid;
    context.shiftedthingpos.x = player->mo->x;
    context.shiftedthingpos.y = player->mo->y;

    const int angle = player->mo->angle >> ANGLETOFINESHIFT;

    x1 = player->mo->x;
    y1 = player->mo->y;
    if(context.compat)
    {
        trace.cos = finecosine[angle];
        trace.sin = finesine[angle];
    }
    x2 = x1 + (USERANGE >> FRACBITS) * finecosine[angle];
    y2 = y1 + (USERANGE >> FRACBITS) * finesine[angle];

    trace.attackrange   = USERANGE; // change it always, for compatibility with revenant mishaps
    context.attackrange = USERANGE;

    const int ptflags = context.compat ? PT_ADDLINES | PT_COMPATIBILITY : PT_ADDLINES;

    // old code:
    //
    // P_PathTraverse ( x1, y1, x2, y2, PT_ADDLINES, PTR_UseTraverse );
    //
    // This added test makes the "oof" sound work on 2s lines -- killough:

    auto playNoWay = [](const Mobj *thing) {
        if(strcasecmp(thing->player->skin->sounds[sk_noway], "none"))
        {
            S_StartSound(thing, GameModeInfo->playerSounds[sk_noway]);
        }
    };

    if(P_PathTraverse({ x1, y1 }, { x2, y2 }, ptflags, PTR_UseTraverse, &context))
    {
        const Mobj *thing = context.compat ? trace.thing : context.thing;
        if(!P_PathTraverse({ x1, y1 }, { x2, y2 }, ptflags, PTR_NoWayTraverse, &context))
            playNoWay(thing);
    }
    else
    {
        int reclevel = 0;
        while(context.portalhit && reclevel < RECURSION_LIMIT)
        {
            ++reclevel;
            context.portalhit = false;
            v2fixed_t v2      = { context.portalpos.x + (context.attackrange >> FRACBITS) * finecosine[angle],
                                  context.portalpos.y + (context.attackrange >> FRACBITS) * finesine[angle] };
            if(P_PathTraverse(context.portalpos, v2, PT_ADDLINES, PTR_UseTraverse, &context))
            {
                if(!P_PathTraverse(context.portalpos, v2, PT_ADDLINES, PTR_NoWayTraverse, &context))
                    playNoWay(context.thing);
                break;
            }
        }
    }
}

//=============================================================================
//
// Intercept Routines
//

// 1/11/98 killough: Intercept limit removed
static intercept_t *intercepts, *intercept_p;

// Check for limit and double size if necessary -- killough
static void check_intercept()
{
    static size_t num_intercepts;
    size_t        offset = intercept_p - intercepts;
    if(offset >= num_intercepts)
    {
        num_intercepts = num_intercepts ? num_intercepts * 2 : 128;
        intercepts     = erealloc(intercept_t *, intercepts, sizeof(*intercepts) * num_intercepts);
        intercept_p    = intercepts + offset;
    }
}

class TraverseInfo
{
public:
    int                        flags;
    divline_t                 &trace; // reference either to global or local
    bool                       hitBlockWithPortals;
    bool                       addedPortal;
    PODCollection<intercept_t> intercepts;
};

//
// PIT_AddLineIntercepts
//
// Looks for lines in the given block
// that intercept the given trace
// to add to the intercepts list.
//
// A line is crossed if its endpoints
// are on opposite sides of the trace.
//
// killough 5/3/98: reformatted, cleaned up
//
static bool PIT_AddLineIntercepts(line_t *ld, polyobj_t *po, void *context)
{
    int       s1;
    int       s2;
    fixed_t   frac;
    divline_t dl;

    auto info = static_cast<TraverseInfo *>(context);
    if(info->flags & PT_REQUIRE_LINE_PORTALS && !(ld->pflags & PS_PASSABLE))
        return true;

    if(info->flags & PT_COMPATIBILITY)
    {
        // avoid precision problems with two routines
        if(info->trace.dx > FRACUNIT * 16 || info->trace.dy > FRACUNIT * 16 || info->trace.dx < -FRACUNIT * 16 ||
           info->trace.dy < -FRACUNIT * 16)
        {
            s1 = P_PointOnDivlineSide(ld->v1->x, ld->v1->y, &info->trace);
            s2 = P_PointOnDivlineSide(ld->v2->x, ld->v2->y, &info->trace);
        }
        else
        {
            s1 = P_PointOnLineSide(info->trace.x, info->trace.y, ld);
            s2 = P_PointOnLineSide(info->trace.x + info->trace.dx, info->trace.y + info->trace.dy, ld);
        }
    }
    else
    {
        s1 = P_PointOnDivlineSidePrecise(ld->v1->x, ld->v1->y, &info->trace);
        s2 = P_PointOnDivlineSidePrecise(ld->v2->x, ld->v2->y, &info->trace);
    }

    if(s1 == s2)
        return true; // line isn't crossed

    // hit the line
    P_MakeDivline(ld, &dl);

    frac = P_InterceptVector(&info->trace, &dl);
    if(info->flags & PT_COMPATIBILITY)
    {
        if(frac < 0)
            return true; // behind source
    }
    else
    {
        s1 = P_PointOnDivlineSidePrecise(info->trace.x, info->trace.y, &dl);
        s2 = P_PointOnDivlineSidePrecise(info->trace.x + info->trace.dx, info->trace.y + info->trace.dy, &dl);
        if(s1 == s2)
            return true; // line isn't crossed
    }

    // Early outs are only possible if we haven't crossed a portal block
    // ioanch 20151230: aim cams never quit
    if(info->flags & PT_ANY_EARLY_OUT && !info->hitBlockWithPortals)
    {
        // try to early out the check
        if(!ld->backsector)
            return false; // stop checking

        // haleyjd: block-all lines block sight
        if(ld->extflags & EX_ML_BLOCKALL)
            return false; // can't see through it
    }

    if(info->flags & PT_COMPATIBILITY)
    {
        check_intercept(); // killough

        intercept_p->frac    = frac;
        intercept_p->isaline = true;
        intercept_p->d.line  = ld;
        intercept_p++;
    }
    else
    {
        intercept_t &inter = info->intercepts.addNew();
        inter.frac         = frac;
        inter.isaline      = true;
        inter.d.line       = ld;

        // if this is a passable portal line, remember we just added it
        // ioanch 20151229: also check sectors
        const sector_t *fsec, *bsec;
        if(Polyobj_IsLine(*ld))
        {
            v2fixed_t point = info->trace.v + info->trace.dv.fixedMul(frac);
            fsec = bsec = R_PointInSubsector(point)->sector;
        }
        else
        {
            fsec = ld->frontsector;
            bsec = ld->backsector;
        }
        if(ld->pflags & PS_PASSABLE ||
           (fsec && (fsec->srf.ceiling.pflags & PS_PASSABLE || fsec->srf.floor.pflags & PS_PASSABLE)) ||
           (bsec && (bsec->srf.ceiling.pflags & PS_PASSABLE || bsec->srf.floor.pflags & PS_PASSABLE)))
        {
            info->addedPortal = true;
        }
    }

    return true; // continue
}

//
// PIT_AddThingIntercepts
//
// killough 5/3/98: reformatted, cleaned up
//
static bool PIT_AddThingIntercepts(Mobj *thing, void *context)
{
    fixed_t   x1, y1;
    fixed_t   x2, y2;
    int       s1, s2;
    divline_t dl;
    fixed_t   frac;

    auto info = static_cast<TraverseInfo *>(context);

    // check a corner to corner crossection for hit
    if((info->trace.dx ^ info->trace.dy) > 0)
    {
        x1 = thing->x - thing->radius;
        y1 = thing->y + thing->radius;
        x2 = thing->x + thing->radius;
        y2 = thing->y - thing->radius;
    }
    else
    {
        x1 = thing->x - thing->radius;
        y1 = thing->y - thing->radius;
        x2 = thing->x + thing->radius;
        y2 = thing->y + thing->radius;
    }

    if(info->flags & PT_COMPATIBILITY)
    {
        s1 = P_PointOnDivlineSide(x1, y1, &info->trace);
        s2 = P_PointOnDivlineSide(x2, y2, &info->trace);
    }
    else
    {
        s1 = P_PointOnDivlineSidePrecise(x1, y1, &info->trace);
        s2 = P_PointOnDivlineSidePrecise(x2, y2, &info->trace);
    }

    if(s1 == s2)
        return true; // line isn't crossed

    dl.x  = x1;
    dl.y  = y1;
    dl.dx = x2 - x1;
    dl.dy = y2 - y1;

    frac = P_InterceptVector(&info->trace, &dl);

    if(frac < 0)
        return true; // behind source

    if(info->flags & PT_COMPATIBILITY)
    {
        check_intercept(); // killough

        intercept_p->frac    = frac;
        intercept_p->isaline = false;
        intercept_p->d.thing = thing;
        intercept_p++;
    }
    else
    {
        intercept_t &inter = info->intercepts.addNew();
        inter.frac         = frac;
        inter.isaline      = false;
        inter.d.thing      = thing;
    }

    return true; // keep going
}

//
// P_TraverseIntercepts
//
// Returns true if the traverser function returns true
// for all lines.
//
// killough 5/3/98: reformatted, cleaned up
//
static bool P_TraverseIntercepts(traverser_t func, fixed_t maxfrac, void *context, TraverseInfo &info)
{
    intercept_t *in = nullptr;
    int          count;
    intercept_t *begin, *end;

    if(info.flags & PT_COMPATIBILITY)
    {
        count = static_cast<int>(intercept_p - intercepts);
        begin = intercepts;
        end   = intercept_p;
    }
    else
    {
        count = (int)info.intercepts.getLength();
        begin = info.intercepts.begin();
        end   = info.intercepts.end();
        for(intercept_t &intercept : info.intercepts)
            if(intercept.frac < 0)
                intercept.frac = D_MAXINT;
    }

    while(count--)
    {
        fixed_t      dist = D_MAXINT;
        intercept_t *scan;
        for(scan = begin; scan < end; scan++)
            if(scan->frac < dist)
                dist = (in = scan)->frac;
        if(dist > maxfrac)
            return true; // checked everything in range

        if(in) // haleyjd: for safety
        {
            if(!func(in, context, info.trace))
                return false; // don't bother going farther
            in->frac = D_MAXINT;
        }
    }
    return true; // everything was traversed
}

//
// P_PathTraverse
//
// Traces a line from x1,y1 to x2,y2,
// calling the traverser function for each.
// Returns true if the traverser function returns true
// for all lines.
//
// killough 5/3/98: reformatted, cleaned up
//
bool P_PathTraverse(v2fixed_t v1, v2fixed_t v2, int flags, traverser_t trav, void *context, divline_t *outTrace)
{
    fixed_t   xt1, yt1;
    fixed_t   xt2, yt2;
    fixed_t   xstep, ystep;
    v2fixed_t partial;
    fixed_t   xintercept, yintercept;
    int       mapx, mapy;
    fixed_t   mapx1, mapy1;
    int       mapxstep, mapystep;
    int       count;

    divline_t    localTrace = {};
    TraverseInfo info       = { .flags = flags, .trace = flags & PT_COMPATIBILITY ? ::trace.dl : localTrace };

    LineIteratorVisiting visiting;
    if(info.flags & PT_COMPATIBILITY)
    {
        validcount++;
        intercept_p = intercepts;
    }
    else
    {
        visiting.lines.init(numlines);
        visiting.polys.init(numPolyObjects);
    }

    if(!(wrapSub(v1.x, bmaporgx) & (MAPBLOCKSIZE - 1)))
        v1.x += FRACUNIT; // don't side exactly on a line

    if(!(wrapSub(v1.y, bmaporgy) & (MAPBLOCKSIZE - 1)))
        v1.y += FRACUNIT; // don't side exactly on a line

    if(info.flags & PT_COMPATIBILITY)
    {
        trace.dl.v  = v1;
        trace.dl.dv = v2 - v1;
    }
    else
    {
        localTrace.v  = v1;
        localTrace.dv = v2 - v1;
    }

    if(outTrace)
    {
        *outTrace = info.trace;
    }

    // This fix is comperr_blockmap from PRBoom+.
    if(demo_version >= 406)
    {
        int64_t _x1, _x2, _y1, _y2;

        _x1 = int64_t(v1.x) - bmaporgx;
        _y1 = int64_t(v1.y) - bmaporgy;
        xt1 = int(_x1 >> MAPBLOCKSHIFT);
        yt1 = int(_y1 >> MAPBLOCKSHIFT);

        mapx1 = int(_x1 >> MAPBTOFRAC);
        mapy1 = int(_y1 >> MAPBTOFRAC);

        _x2 = int64_t(v2.x) - bmaporgx;
        _y2 = int64_t(v2.y) - bmaporgy;
        xt2 = int(_x2 >> MAPBLOCKSHIFT);
        yt2 = int(_y2 >> MAPBLOCKSHIFT);

        v1.x = wrapSub(v1.x, bmaporgx);
        v1.y = wrapSub(v1.y, bmaporgy);
        v2.x = wrapSub(v2.x, bmaporgx);
        v2.y = wrapSub(v2.y, bmaporgy);
    }
    else
    {
        v1.x -= bmaporgx;
        v1.y -= bmaporgy;
        xt1   = v1.x >> MAPBLOCKSHIFT;
        yt1   = v1.y >> MAPBLOCKSHIFT;

        mapx1 = v1.x >> MAPBTOFRAC;
        mapy1 = v1.y >> MAPBTOFRAC;

        v2.x -= bmaporgx;
        v2.y -= bmaporgy;
        xt2   = v2.x >> MAPBLOCKSHIFT;
        yt2   = v2.y >> MAPBLOCKSHIFT;
    }

    if(info.flags & PT_EARLY_OUT_OF_BOUNDS && (xt1 < 0 || yt1 < 0 || xt1 >= bmapwidth || yt1 >= bmapheight || xt2 < 0 ||
                                               yt2 < 0 || xt2 >= bmapwidth || yt2 >= bmapheight))
    {
        return false;
    }

    if(xt2 > xt1)
    {
        mapxstep  = 1;
        partial.x = FRACUNIT - (mapx1 & (FRACUNIT - 1));
        ystep     = FixedDiv(wrapSub(v2.y, v1.y), D_abs(wrapSub(v2.x, v1.x)));
    }
    else if(xt2 < xt1)
    {
        mapxstep  = -1;
        partial.x = mapx1 & (FRACUNIT - 1);
        ystep     = FixedDiv(wrapSub(v2.y, v1.y), D_abs(wrapSub(v2.x, v1.x)));
    }
    else
    {
        mapxstep  = 0;
        partial.x = FRACUNIT;
        ystep     = 256 * FRACUNIT;
    }

    yintercept = mapy1 + FixedMul(partial.x, ystep);

    if(yt2 > yt1)
    {
        mapystep  = 1;
        partial.y = FRACUNIT - (mapy1 & (FRACUNIT - 1));
        xstep     = FixedDiv(wrapSub(v2.x, v1.x), D_abs(wrapSub(v2.y, v1.y)));
    }
    else if(yt2 < yt1)
    {
        mapystep  = -1;
        partial.y = mapy1 & (FRACUNIT - 1);
        xstep     = FixedDiv(wrapSub(v2.x, v1.x), D_abs(wrapSub(v2.y, v1.y)));
    }
    else
    {
        mapystep  = 0;
        partial.y = FRACUNIT;
        xstep     = 256 * FRACUNIT;
    }

    xintercept = mapx1 + FixedMul(partial.y, xstep);

    // From ZDoom (usable under the GPLv3):
    // [RH] Fix for traces that pass only through blockmap corners. In that case,
    // xintercept and yintercept can both be set ahead of mapx and mapy, so the
    // for loop would never advance anywhere.
    if(!(info.flags & PT_COMPATIBILITY) && !vanilla_heretic && abs(xstep) == FRACUNIT && abs(ystep) == FRACUNIT)
    {
        if(ystep < 0)
            partial.x = FRACUNIT - partial.x;
        if(xstep < 0)
            partial.y = FRACUNIT - partial.y;
        if(partial.x == partial.y)
        {
            xintercept = xt1 << FRACBITS;
            yintercept = yt1 << FRACBITS;
        }
    }

    // Step through map blocks.
    // Count is present to prevent a round off error
    // from skipping the break.

    mapx = xt1;
    mapy = yt1;

    const int maxcount = info.flags & PT_COMPATIBILITY ? 64 : 100;

    auto visitBlockForLines = [&info, &visiting](int mapx, int mapy) {
        if(!(info.flags & PT_ADDLINES))
            return true;
        // haleyjd 05/17/13: check portalmap; once we enter a cell with
        // a line portal in it, we can't short-circuit any further and must
        // build a full intercepts list.
        // ioanch 20151229: don't just check for line portals, also consider
        // floor/ceiling

        // check this earlier to avoid mutations. I admit it's redundant with what P_BlockLinesIterator does.
        if(mapx < 0 || mapy < 0 || mapx >= bmapwidth || mapy >= bmapheight)
            return true;
        if(!(info.flags & PT_COMPATIBILITY) && P_BlockHasLinkedPortals(mapy * bmapwidth + mapx, true))
            info.hitBlockWithPortals = true;
        bool result = P_BlockLinesIterator(mapx, mapy, PIT_AddLineIntercepts, R_NOGROUP, &info,
                                           info.flags & PT_COMPATIBILITY ? nullptr : &visiting);

        if(!(info.flags & PT_COMPATIBILITY) && result)
        {
            // haleyjd 08/20/13: optimization
            // we can go back to short-circuiting in future blockmap cells if we haven't
            // actually intercepted any portal lines yet.
            if(!info.addedPortal)
                info.hitBlockWithPortals = false;
        }
        return result;
    };

    auto visitBlockForThings = [&info](int mapx, int mapy) {
        if(!(info.flags & PT_ADDTHINGS))
            return true;
        return P_BlockThingsIterator(mapx, mapy, PIT_AddThingIntercepts, &info);
    };

    for(count = 0; count < maxcount; count++)
    {
        if(!(info.flags & PT_REQUIRE_LINE_PORTALS) || P_BlockHasLinkedPortals(mapy * bmapwidth + mapx, false))
        {
            if(!visitBlockForLines(mapx, mapy) || !visitBlockForThings(mapx, mapy))
                return false; // early out
        }

        if(!(info.flags & PT_COMPATIBILITY) && (mapxstep | mapystep) == 0)
            break;

        if(info.flags & PT_COMPATIBILITY || vanilla_heretic)
        {
            if(mapx == xt2 && mapy == yt2)
                break;
            // Original code - this fails to account for all cases.
            if((yintercept >> FRACBITS) == mapy)
            {
                yintercept += ystep;
                mapx       += mapxstep;
            }
            else if((xintercept >> FRACBITS) == mapx)
            {
                xintercept += xstep;
                mapy       += mapystep;
            }
            continue;
        }

        // From ZDoom (usable under the GPLv3):
        // This is the fix for the "Anywhere Moo" bug, which caused monsters to
        // occasionally see the player through an arbitrary number of walls in
        // Doom 1.2, and persisted into Heretic, Hexen, and some versions of
        // ZDoom.
        switch((((yintercept >> FRACBITS) == mapy) << 1) | ((xintercept >> FRACBITS) == mapx))
        {
        case 0:
            // Neither xintercept nor yintercept match!
            // Continuing won't make things any better, so we might as well stop.
            count = maxcount;
            break;
        case 1:
            // xintercept matches
            xintercept += xstep;
            mapy       += mapystep;
            if(mapy == yt2)
                mapystep = 0;
            break;
        case 2:
            // yintercept matches
            yintercept += ystep;
            mapx       += mapxstep;
            if(mapx == xt2)
                mapxstep = 0;
            break;
        case 3:
            // xintercept and yintercept both match
            // The trace is exiting a block through its corner. Not only does the
            // block being entered need to be checked (which will happen when this
            // loop continues), but the other two blocks adjacent to the corner
            // also need to be checked.
            // FIXME: memoize P_BlockHasLinkedPortals(..., false)
            if(!(info.flags & PT_REQUIRE_LINE_PORTALS) || P_BlockHasLinkedPortals(mapy * ::bmapwidth + mapx, false))
            {
                if(!visitBlockForLines(mapx + mapxstep, mapy) || !visitBlockForLines(mapx, mapy + mapystep) ||
                   !visitBlockForThings(mapx + mapxstep, mapy) || !visitBlockForThings(mapx, mapy + mapystep))
                {
                    return false;
                }
            }
            xintercept += xstep;
            yintercept += ystep;
            mapx       += mapxstep;
            mapy       += mapystep;
            if(mapx == xt2)
                mapxstep = 0;
            if(mapy == yt2)
                mapystep = 0;
            break;
        }
    }

    // go through the sorted list
    return P_TraverseIntercepts(trav, FRACUNIT, context, info);
}

// EOF

