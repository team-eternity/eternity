//
// The Eternity Engine
// Copyright (C) 2025 Stephen McGranahan et al.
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
// Purpose: Slopes.
// Authors: Stephen McGranahan, Ioan Chera, Max Waine
//

#include "z_zone.h"

#include "c_io.h"
#include "doomdef.h"
#include "e_hash.h"
#include "e_exdata.h"
#include "e_udmf.h"
#include "ev_specials.h"
#include "i_system.h"
#include "m_bbox.h"
#include "p_map3d.h"
#include "p_maputl.h"
#include "p_portal.h"
#include "p_slopes.h"
#include "p_spec.h"
#include "r_defs.h"
#include "r_main.h"
#include "r_state.h"
#include "v_misc.h"

slopeheight_t *pSlopeHeights;

struct midtexextras_t
{
    Surfaces<pslope_t *>       slopes;
    Surfaces<fixed_t>          referenceHeights;
    int                        lineindex;
    DLListItem<midtexextras_t> indexlink;
};

static EHashTable<midtexextras_t, EIntHashKey, &midtexextras_t::lineindex, &midtexextras_t::indexlink> pMidTexExtras;

static void P_calcNormal(pslope_t *ret, surf_e type)
{
    v3float_t v1 = ret->of;

    v3float_t v2 = { v1.x, v1.y + 10.0f, P_GetZAtf(ret, v2.x, v2.y) };

    v3float_t v3 = { v1.x + 10.0f, v1.y, P_GetZAtf(ret, v3.x, v3.y) };

    v3float_t d1, d2;
    if(type == surf_ceil)
    {
        d1 = v1 - v3;
        d2 = v2 - v3;
    }
    else
    {
        d1 = v1 - v2;
        d2 = v3 - v2;
    }

    ret->normalf  = d1 % d2;
    ret->normalf /= ret->normalf.abs();
    ret->normal   = v3fixed_t::floatToFixed(ret->normalf);
}

//
// P_MakeSlope
//
// Alocates and fill the contents of a slope structure.
//
static pslope_t *P_MakeSlope(const v3float_t &o, const v2float_t &d, const float zdelta, const surface_t *surface,
                             surf_e type, const int *groupid)
{
    pslope_t *ret = ecalloctag(pslope_t *, 1, sizeof(pslope_t), PU_LEVEL, nullptr);

    ret->of = o;
    ret->o  = v3fixed_t::floatToFixed(ret->of);

    ret->df = d;
    ret->d  = v2fixed_t::floatToFixed(ret->df);

    ret->zdeltaf = zdelta;
    ret->zdelta  = M_FloatToFixed(ret->zdeltaf);

    P_calcNormal(ret, type);

    //
    // Setup the sector refs
    //
    if(surface)
    {
        ret->surfaceZOffset  = ret->o.z - surface->height;
        ret->surfaceZOffsetF = ret->of.z - surface->heightf;
    }

    ret->groupid = groupid;

    return ret;
}

static pslope_t *P_MakeSlope(const v3float_t &v1, const v3float_t &v2, const v3float_t &v3, const surface_t *surface,
                             surf_e type, const int *groupid)
{
    // ax + by + cz + d = 0, where c is never zero, so instead let's have:
    // ax + by + c = z
    float delta = v1.x * v2.y + v2.x * v3.y + v3.x * v1.y - v3.x * v2.y - v2.x * v1.y - v1.x * v3.y;
    if(!delta)
    {
        return nullptr;
    }
    float delta_a = v1.z * v2.y + v2.z * v3.y + v3.z * v1.y - v3.z * v2.y - v2.z * v1.y - v1.z * v3.y;
    float delta_b = v1.x * v2.z + v2.x * v3.z + v3.x * v1.z - v3.x * v2.z - v2.x * v1.z - v1.x * v3.z;
    //    float delta_c = v1.x * v2.y * v3.z + v2.x * v3.y * v1.z + v3.x * v1.y * v2.z - v3.x * v2.y * v1.z -
    //                    v2.x * v1.y * v3.z - v1.x * v3.y * v2.z;

    float a = delta_a / delta;
    float b = delta_b / delta;
    //    float c = delta_c / delta;

    pslope_t *ret = ecalloctag(pslope_t *, 1, sizeof(pslope_t), PU_LEVEL, nullptr);

    ret->of = v1;
    ret->o  = v3fixed_t::floatToFixed(ret->of);

    ret->df = v2float_t{ a, b }; // most slopes will be less than 1.0
    if(!ret->df.x && !ret->df.y)
        ret->df.x = 1.0f; // put some value for actually flat slopes
    else
    {
        // Normalize it to 32 length
        ret->df /= ret->df.abs();
    }
    ret->d = v2fixed_t::floatToFixed(ret->df);

    ret->zdeltaf = a * ret->df.x + b * ret->df.y;
    ret->zdelta  = M_FloatToFixed(ret->zdeltaf);

    P_calcNormal(ret, type);
    //
    // Setup the sector refs
    //
    if(surface)
    {
        ret->surfaceZOffset  = ret->o.z - surface->height;
        ret->surfaceZOffsetF = ret->of.z - surface->heightf;
    }

    ret->groupid = groupid;
    return ret;
}

static pslope_t *P_MakeSlope(const vertex_t &v1, float zsurf1, const vertex_t &v2, float zsurf2, const vertex_t &v3,
                             float zsurf3, const surface_t &surface, surf_e type, const int *groupid)
{
    v3float_t vectors[3] = {
        { v1.fx, v1.fy, zsurf1 },
        { v2.fx, v2.fy, zsurf2 },
        { v3.fx, v3.fy, zsurf3 },
    };
    return P_MakeSlope(vectors[0], vectors[1], vectors[2], &surface, type, groupid);
}

//
// P_CopySlope
//
// If source sector is sloped, this allocates and places a copy of the slope structure to the targeted sector surface.
// If source is not sloped, this removes the target surface slope and matches its flat height.
//
static void P_CopySlope(const sector_t &sourceSector, sector_t &destinationSector, surf_e surf)
{
    const pslope_t *sourceSlope        = sourceSector.srf[surf].slope;
    surface_t      &destinationSurface = destinationSector.srf[surf];
    if(!sourceSlope)
    {
        destinationSurface.slope = nullptr; // clear the slope if source is none
        P_SetSectorHeight(destinationSector, surf, sourceSector.srf[surf].height);
        return;
    }
    pslope_t *ret = emalloctag(pslope_t *, sizeof(pslope_t), PU_LEVEL, nullptr);
    *ret          = *sourceSlope;
    ret->groupid  = &destinationSector.groupid;

    //
    // Setup the sector refs
    //
    ret->surfaceZOffset  = ret->o.z - destinationSurface.height;
    ret->surfaceZOffsetF = ret->of.z - destinationSurface.heightf;

    destinationSurface.slope = ret;
}

// Calculate difference from nominal floor height given by slope on top of a sector
fixed_t P_GetSlopedSectorFloorDelta(const rendersector_t &sector, const pslope_t *slope)
{
    fixed_t maxz = D_MININT;
    for(int j = 0; j < sector.linecount; ++j)
    {
        const line_t &line = *sector.lines[j];
        fixed_t       z    = P_GetZAt(slope, line.v1->x, line.v1->y);
        if(z > maxz)
            maxz = z;
        z = P_GetZAt(slope, line.v2->x, line.v2->y);
        if(z > maxz)
            maxz = z;
    }
    return maxz - sector.srf.floor.height;
}
// Same for ceiling
fixed_t P_GetSlopedSectorCeilingDelta(const rendersector_t &sector, const pslope_t *slope)
{
    fixed_t minz = D_MAXINT;
    for(int j = 0; j < sector.linecount; ++j)
    {
        const line_t &line = *sector.lines[j];
        fixed_t       z    = P_GetZAt(slope, line.v1->x, line.v1->y);
        if(z < minz)
            minz = z;
        z = P_GetZAt(slope, line.v2->x, line.v2->y);
        if(z < minz)
            minz = z;
    }
    return minz - sector.srf.ceiling.height;
}

fixed_t P_GetSlopedSectorBaseDelta(const rendersector_t &sector, surf_e surf, const pslope_t *slope)
{
    fixed_t          extremum = surf == surf_floor ? D_MAXINT : D_MININT;
    const surface_t &surface  = sector.srf[surf];
    for(int j = 0; j < sector.linecount; ++j)
    {
        const line_t &line = *sector.lines[j];
        fixed_t       z    = P_GetZAt(slope, line.v1->x, line.v1->y);
        if(isOuter(surf, z, extremum))
            extremum = z;
        z = P_GetZAt(slope, line.v2->x, line.v2->y);
        if(isOuter(surf, z, extremum))
            extremum = z;
    }
    return extremum - surface.height;
}
//
// Sets up the slope height list per sector.
//
static void P_initSlopeHeights()
{
    // Have a user pointer because we use this during setup, and we want it null
    pSlopeHeights = ecalloctag(slopeheight_t *, numsectors, sizeof(*pSlopeHeights), PU_LEVEL,
                               reinterpret_cast<void **>(&pSlopeHeights));
    for(int i = 0; i < numsectors; ++i)
    {
        const sector_t &sector = sectors[i];
        if((!sector.srf.floor.slope && !sector.srf.ceiling.slope) || !sector.linecount)
            continue;

        if(sector.srf.floor.slope)
            pSlopeHeights[i].floordelta = P_GetSlopedSectorFloorDelta(sector, sector.srf.floor.slope);
        if(sector.srf.ceiling.slope)
        {
            pSlopeHeights[i].ceilingdelta = P_GetSlopedSectorCeilingDelta(sector, sector.srf.ceiling.slope);
        }
        for(surf_e surf : SURFS)
        {
            if(sector.srf[surf].slope)
            {
                pSlopeHeights[i].slopebasedelta[surf] =
                    P_GetSlopedSectorBaseDelta(sector, surf, sector.srf[surf].slope);
            }
        }
        if(!sector.srf.ceiling.slope)
            pSlopeHeights[i].touchheight = pSlopeHeights[i].floordelta;
        else if(!sector.srf.floor.slope)
            pSlopeHeights[i].touchheight = -pSlopeHeights[i].ceilingdelta;
        else
        {
            fixed_t mindiff = D_MAXINT;
            for(int j = 0; j < sector.linecount; ++j)
            {
                const line_t &line = *sector.lines[j];
                fixed_t       zc   = P_GetZAt(sector.srf.ceiling.slope, line.v1->x, line.v1->y);
                fixed_t       zf   = P_GetZAt(sector.srf.floor.slope, line.v1->x, line.v1->y);
                if(zc - zf < mindiff)
                    mindiff = zc - zf;
                zc = P_GetZAt(sector.srf.ceiling.slope, line.v2->x, line.v2->y);
                zf = P_GetZAt(sector.srf.floor.slope, line.v2->x, line.v2->y);
                if(zc - zf < mindiff)
                    mindiff = zc - zf;
            }
            pSlopeHeights[i].touchheight = sector.srf.ceiling.height - sector.srf.floor.height - mindiff;
        }
    }
}

//
// After we spawn slopes, we need to update all map spawned things to fit their sloped positions
//
void P_repositionThingsOnSlopes()
{
    for(int i = 0; i < numsectors; ++i)
    {
        const sector_t &sector = sectors[i];
        if(!sector.srf.floor.slope && !sector.srf.ceiling.slope)
            continue;
        for(Mobj *mo = sector.thinglist; mo; mo = mo->snext)
        {
            P_CheckPositionExt(mo, mo->x, mo->y, mo->z);
            mo->zref = clip.zref; // Update the Z references so they reposition vertically to slopes
        }
    }
}

//
// Called from P_SpawnDeferredSpecials, this performs extra setup on slopes after they've been
// spawned.
//
void P_PostProcessSlopes()
{
    P_initSlopeHeights();
    P_repositionThingsOnSlopes();
}

void P_PreZoneFreeMidTexExtras()
{
    pMidTexExtras.destroy(); // the elements will be purged by PU_LEVEL
}

void P_SpawnMidTexExtras()
{
    pMidTexExtras.initialize(127);
    for(int i = 0; i < numlines; ++i)
    {
        const line_t &line = lines[i];
        if(!line.backsector || !(line.flags & ML_TWOSIDED))
            continue;
        const float lineLength = sqrtf(powf(line.v2->fx - line.v1->fx, 2) + powf(line.v2->fy - line.v1->fy, 2));
        if(!lineLength)
            continue;

        midtexextras_t *element = nullptr;
        if(line.intflags & MLI_DYNASEGLINE)
        {
            element            = estructalloctag(midtexextras_t, 1, PU_LEVEL);
            element->lineindex = i;
            pMidTexExtras.addObject(element);
            const v2fixed_t middle = { line.v1->x + line.dx / 2, line.v1->y + line.dy / 2 };
            const sector_t *sector = R_PointInSubsector(middle)->sector;

            element->referenceHeights.floor   = sector->srf.floor.height;
            element->referenceHeights.ceiling = sector->srf.ceiling.height;

            continue; // slopes irrelevant if polyobject
        }

        if(!(line.flags & ML_3DMIDTEX) || line.extflags & EX_ML_WRAPMIDTEX)
        {
            continue;
        }

        const side_t   &side        = sides[line.sidenum[0]];
        const int       skew        = side.middleSkewType();
        const pslope_t *sectorSlope = nullptr;
        switch(skew)
        {
        case SKEW_NONE:          continue;
        case SKEW_FRONT_FLOOR:   sectorSlope = line.frontsector->srf.floor.slope; break;
        case SKEW_FRONT_CEILING: sectorSlope = line.frontsector->srf.ceiling.slope; break;
        case SKEW_BACK_FLOOR:    sectorSlope = line.backsector->srf.floor.slope; break;
        case SKEW_BACK_CEILING:  sectorSlope = line.backsector->srf.ceiling.slope; break;
        default:                 I_Error("Wrong skew case\n");
        }
        if(!sectorSlope || !sectorSlope->zdelta)
            continue;

        const float zdiff =
            P_GetZAtf(sectorSlope, line.v2->fx, line.v2->fy) - P_GetZAtf(sectorSlope, line.v1->fx, line.v1->fy);

        fixed_t texbot = 0;
        fixed_t textop = 0;

        // Deliberately no point; this is for building up
        P_Get3DMidTexHeights(line, side, texbot, textop, nullptr);

        Surfaces<pslope_t *> lineSlopes;
        const v2float_t      normDir = { -line.ny, line.nx };
        const float          zdelta  = zdiff / lineLength;
        lineSlopes.floor   = P_MakeSlope(v3float_t{ line.v1->fx, line.v1->fy, M_FixedToFloat(textop) }, normDir, zdelta,
                                         nullptr, surf_floor, &line.frontsector->groupid);
        lineSlopes.ceiling = P_MakeSlope(v3float_t{ line.v1->fx, line.v1->fy, M_FixedToFloat(texbot) }, normDir, zdelta,
                                         nullptr, surf_ceil, &line.frontsector->groupid);
        if(!element)
        {
            element            = estructalloctag(midtexextras_t, 1, PU_LEVEL);
            element->lineindex = i;
            pMidTexExtras.addObject(element);
            element->referenceHeights.floor = element->referenceHeights.ceiling = D_MININT;
        }
        element->slopes = lineSlopes;
    }
}

Surfaces<pslope_t *> *P_Get3DMidTexSlopes(const line_t &line)
{
    midtexextras_t *element = pMidTexExtras.objectForKey(eindex(&line - lines));
    return element && element->slopes.floor && element->slopes.ceiling ? &element->slopes : nullptr;
}

const Surfaces<fixed_t> *P_GetMidTexPolyobjectReference(const line_t &line)
{
    const midtexextras_t *element = pMidTexExtras.objectForKey(eindex(&line - lines));
    return element && element->referenceHeights.floor != D_MININT ? &element->referenceHeights : nullptr;
}

//
// P_MakeLineNormal
//
// Calculates a 2D normal for the given line and stores it in the line
//
void P_MakeLineNormal(line_t *line)
{
    float linedx, linedy, length;

    linedx = line->v2->fx - line->v1->fx;
    linedy = line->v2->fy - line->v1->fy;

    length   = (float)sqrt(linedx * linedx + linedy * linedy);
    line->nx = linedy / length;
    line->ny = -linedx / length;
}

//
// P_GetExtent
//
// Returns the distance to the first line within the sector that
// is intersected by a line parallel to the plane normal with the point (ox, oy)
//
static float P_GetExtent(const sector_t &sector, const line_t &line, const v2float_t &o, const v2float_t &d)
{
    float fardist = -1.0f;

    // Poll all the lines and find the vertex that is the furthest away from
    // the slope line.
    for(int i = 0; i < sector.linecount; i++)
    {
        const line_t &li = *sector.lines[i];
        float         dist;

        // Don't compare to the slope line.
        if(&li == &line)
            continue;

        dist = fabsf((li.v1->fx - o.x) * d.x + (li.v1->fy - o.y) * d.y);
        if(dist > fardist)
            fardist = dist;

        dist = fabsf((li.v2->fx - o.x) * d.x + (li.v2->fy - o.y) * d.y);
        if(dist > fardist)
            fardist = dist;
    }

    return fardist;
}

//
// P_getSlopeProps
//
// haleyjd 02/05/13: Get slope properties for a static init function.
//
static void P_getSlopeProps(int staticFn, bool &frontfloor, bool &backfloor, bool &frontceil, bool &backceil,
                            const int *args)
{
    struct staticslopeprops_t
    {
        int  staticFn;
        bool frontfloor;
        bool backfloor;
        bool frontceil;
        bool backceil;
    };
    static staticslopeprops_t props[] = {
        { EV_STATIC_SLOPE_FSEC_FLOOR,             true,  false, false, false },
        { EV_STATIC_SLOPE_FSEC_CEILING,           false, false, true,  false },
        { EV_STATIC_SLOPE_FSEC_FLOOR_CEILING,     true,  false, true,  false },
        { EV_STATIC_SLOPE_BSEC_FLOOR,             false, true,  false, false },
        { EV_STATIC_SLOPE_BSEC_CEILING,           false, false, false, true  },
        { EV_STATIC_SLOPE_BSEC_FLOOR_CEILING,     false, true,  false, true  },
        { EV_STATIC_SLOPE_BACKFLOOR_FRONTCEILING, false, true,  true,  false },
        { EV_STATIC_SLOPE_FRONTFLOOR_BACKCEILING, true,  false, false, true  },
    };

    // Handle parameterized slope
    if(staticFn == EV_STATIC_SLOPE_PARAM)
    {
        int floor = args[0];
        if(floor < 0 || floor > 3)
            floor = 0;
        int ceiling = args[1];
        if(ceiling < 0 || ceiling > 3)
            ceiling = 0;
        frontfloor = !!(floor & 1);
        backfloor  = !!(floor & 2);
        frontceil  = !!(ceiling & 1);
        backceil   = !!(ceiling & 2);
        return;
    }

    for(size_t i = 0; i < earrlen(props); i++)
    {
        if(staticFn == props[i].staticFn)
        {
            frontfloor = props[i].frontfloor;
            backfloor  = props[i].backfloor;
            frontceil  = props[i].frontceil;
            backceil   = props[i].backceil;
            break;
        }
    }
}

//
// P_SpawnSlope_Line
//
// Creates one or more slopes based on the given line type and front/back
// sectors.
//
void P_SpawnSlope_Line(int linenum, int staticFn)
{
    bool frontfloor = false, backfloor = false, frontceil = false, backceil = false;

    line_t &line = lines[linenum];
    P_getSlopeProps(staticFn, frontfloor, backfloor, frontceil, backceil, line.args);

    // SoM: We don't need the line to retain its special type
    line.special = 0;

    if(!(frontfloor || backfloor || frontceil || backceil) &&
       staticFn != EV_STATIC_SLOPE_PARAM) // don't scream on trivial Plane_Align
    {
        C_Printf(FC_ERROR "P_SpawnSlope_Line: called with non-slope line special.");
        return;
    }

    if(!line.backsector)
    {
        C_Printf(FC_ERROR "P_SpawnSlope_Line: used on one-sided line %d.", linenum);
        return;
    }

    const v2float_t origin = { (line.v2->fx + line.v1->fx) * 0.5f, (line.v2->fy + line.v1->fy) * 0.5f };

    v2float_t direction;
    float     extent;
    v3float_t point;
    float     dz;
    if(frontfloor || frontceil)
    {
        // Do the front sector
        direction.x = line.nx;
        direction.y = line.ny;

        extent = P_GetExtent(*line.frontsector, line, origin, direction);

        if(extent < 0.0f)
        {
            C_Printf(FC_ERROR "P_SpawnSlope_Line: no frontsector extent for line %d\n", linenum);
            return;
        }

        // reposition the origin according to the extent
        point.x   = origin.x + direction.x * extent;
        point.y   = origin.y + direction.y * extent;
        direction = -direction;

        if(frontfloor)
        {
            point.z = line.frontsector->srf.floor.heightf;
            dz      = (line.backsector->srf.floor.heightf - point.z) / extent;

            line.frontsector->srf.floor.slope =
                P_MakeSlope(point, direction, dz, &line.frontsector->srf.floor, surf_floor, &line.frontsector->groupid);
        }
        if(frontceil)
        {
            point.z = line.frontsector->srf.ceiling.heightf;
            dz      = (line.backsector->srf.ceiling.heightf - point.z) / extent;

            line.frontsector->srf.ceiling.slope = P_MakeSlope(point, direction, dz, &line.frontsector->srf.ceiling,
                                                              surf_ceil, &line.frontsector->groupid);
        }
    }

    if(backfloor || backceil)
    {
        // Backsector
        direction.x = -line.nx;
        direction.y = -line.ny;

        extent = P_GetExtent(*line.backsector, line, origin, direction);

        if(extent < 0.0f)
        {
            C_Printf(FC_ERROR "P_SpawnSlope_Line: no backsector extent for line %d\n", linenum);
            return;
        }

        // reposition the origin according to the extent
        point.x   = origin.x + direction.x * extent;
        point.y   = origin.y + direction.y * extent;
        direction = -direction;

        if(backfloor)
        {
            point.z = line.backsector->srf.floor.heightf;
            dz      = (line.frontsector->srf.floor.heightf - point.z) / extent;

            line.backsector->srf.floor.slope =
                P_MakeSlope(point, direction, dz, &line.backsector->srf.floor, surf_floor, &line.backsector->groupid);
        }
        if(backceil)
        {
            point.z = line.backsector->srf.ceiling.heightf;
            dz      = (line.frontsector->srf.ceiling.heightf - point.z) / extent;

            line.backsector->srf.ceiling.slope =
                P_MakeSlope(point, direction, dz, &line.backsector->srf.ceiling, surf_ceil, &line.backsector->groupid);
        }
    }

    /*
    // haleyjd: what's this?? inconsequential.
    if(!line->tag)
       return;
    */
}

void P_SpawnSectorPlaneEquationSlopes(const UDMFSetupSettings &setupSettings)
{
    if(!setupSettings.hasSectorData())
        return;
    for(int i = 0; i < numsectors; ++i)
    {
        sector_t &sector = sectors[i];
        if(!sector.linecount) // phantom sectors don't matter; we use a line
            continue;
        for(surf_e surf : SURFS)
        {
            double a, b, c, d;
            setupSettings.getSectorPlane(i, surf, a, b, c, d);
            if(!c || (!a && !b))
                continue;
            // ax + by + cz + d = 0
            // z = mx + ny + p
            // where: m = -a/c, n = -b/c, p = -d/c

            const double m = -a / c, n = -b / c, p = -d / c;

            // Pick a vertex for the origin
            const vertex_t *vertex = sector.lines[0]->v1;
            v3float_t       origin = { .x = vertex->fx, .y = vertex->fy };

            origin.z             = m * origin.x + n * origin.y + p;
            v2float_t direction  = { (float)m, (float)n };
            direction           /= direction.abs();
            const float zdelta   = m * direction.x + n * direction.y;

            sector.srf[surf].slope = P_MakeSlope(origin, direction, zdelta, &sector.srf[surf], surf, &sector.groupid);
        }
    }
}

void P_SpawnVertexSlopes(const UDMFSetupSettings &setupSettings)
{
    if(!setupSettings.hasVertexData())
        return; // early out for most maps
    for(int i = 0; i < numsectors; ++i)
    {
        sector_t &sector = sectors[i];
        if(sector.linecount != 3)
            continue;
        const vertex_t *sectorVertices[3];
        int             numSectorVertices = 0;
        for(int j = 0; j < sector.linecount; ++j)
        {
            const line_t *line = sector.lines[j];
            for(const vertex_t *vertex : { line->v1, line->v2 })
            {
                for(int k = 0; k < numSectorVertices; ++k)
                {
                    if(sectorVertices[k] == vertex)
                        goto nextVertex;
                }
                if(numSectorVertices == 3)
                {
                    // already 3 and we'd add another, so no good
                    goto nextSector;
                }
                sectorVertices[numSectorVertices++] = vertex;
            nextVertex:;
            }
        }
        if(numSectorVertices != 3)
            continue;
        for(surf_e surf : SURFS)
        {
            bool   hasOffsets = false;
            double zcoord[3];
            int    numOffsets = 0;
            for(const vertex_t *vertex : sectorVertices)
            {
                int           index  = eindex(vertex - ::vertexes);
                const double *zvalue = setupSettings.getVertexSlopeZ(index, surf);
                if(zvalue)
                {
                    hasOffsets = true;

                    zcoord[numOffsets++] = *zvalue;
                }
                else
                    zcoord[numOffsets++] = sector.srf[surf].heightf;
            }
            if(!hasOffsets)
                continue;
            sector.srf[surf].slope = P_MakeSlope(
                *sectorVertices[0], static_cast<float>(zcoord[0]), *sectorVertices[1], static_cast<float>(zcoord[1]),
                *sectorVertices[2], static_cast<float>(zcoord[2]), sector.srf[surf], surf, &sector.groupid);
        }
    nextSector:;
    }
}

//
// Copies a slope plane (ceil/floor) from tagged sector to dest
//
static void P_copyPlane(int tag, sector_t *dest, surf_e type)
{
    for(int secnum = -1; (secnum = P_FindSectorFromTag(tag, secnum)) != -1;)
    {
        // Deliberately overwrite the plane_align slope
        const sector_t &srcsec = sectors[secnum];
        if(srcsec.srf[type].slope)
        {
            P_CopySlope(srcsec, *dest, type);
            return;
        }
    }
}

//
// Implements Plane_Copy(frontfloortag, frontceiltag, backfloortag, backceiltag, shareslope)
// shareslope copies w/ flags:
// 1: Front floor copied to back,   2: Back floor copied to front
// 4: Front ceil copied to back,    8: Back ceil copied to front
//
// * ExtraData: 493
// * Hexen:     118
//
static void P_copySectorSlopeParam(line_t *line)
{
    // If there's no backsector, only consider args[0] and args[1]
    for(int i = 0; i <= (line->backsector ? 3 : 1); i++)
    {
        if(line->args[i])
        {
            // If i is 2 or 3, backsector is dest, else frontsec is. If i is odd then copy to ceil
            P_copyPlane(line->args[i], i & 2 ? line->backsector : line->frontsector, i & 1 ? surf_ceil : surf_floor);
        }
    }

    const int     shareslope       = line->args[4];
    constexpr int frontFloorToBack = 1;
    constexpr int backFloorToFront = 2;
    constexpr int floorBits        = frontFloorToBack | backFloorToFront;
    constexpr int frontCeilToBack  = 4;
    constexpr int backCeilToFront  = 8;
    constexpr int ceilingBits      = frontCeilToBack | backCeilToFront;
    if(line->backsector)
    {
        if((shareslope & floorBits) == frontFloorToBack)
        {
            P_CopySlope(*line->frontsector, *line->backsector, surf_floor);
        }
        else if((shareslope & floorBits) == backFloorToFront)
        {
            P_CopySlope(*line->backsector, *line->frontsector, surf_floor);
        }
        else if((shareslope & floorBits) == floorBits)
        {
            C_Printf(FC_ERROR "P_CopySectorSlopeParam: Plane_Copy[4] flags 1 and 2 are mutually"
                              " exclusive.\n");
        }

        if((shareslope & ceilingBits) == frontCeilToBack)
        {
            P_CopySlope(*line->frontsector, *line->backsector, surf_ceil);
        }
        else if((shareslope & ceilingBits) == backCeilToFront)
        {
            P_CopySlope(*line->backsector, *line->frontsector, surf_ceil);
        }
        else if((shareslope & ceilingBits) == ceilingBits)
        {
            C_Printf(FC_ERROR "P_CopySectorSlopeParam: Plane_Copy[4] flags 4 and 8 are mutually"
                              " exclusive.\n");
        }
    }

    line->special = 0;
}

//
// P_CopySectorSlope
//
// Searches through tagged sectors and copies
//
void P_CopySectorSlope(line_t *line, int staticFn)
{
    sector_t *fsec = line->frontsector;
    int       i;
    bool      copyFloor   = false;
    bool      copyCeiling = false;

    switch(staticFn)
    {
    case EV_STATIC_SLOPE_FRONTFLOOR_TAG: //
        copyFloor = true;
        break;
    case EV_STATIC_SLOPE_FRONTCEILING_TAG: //
        copyCeiling = true;
        break;
    case EV_STATIC_SLOPE_FRONTFLOORCEILING_TAG: //
        copyFloor = copyCeiling = true;
        break;
    case EV_STATIC_SLOPE_PARAM_TAG: //
        P_copySectorSlopeParam(line);
        return;
    default: //
        I_Error("P_CopySectorSlope: unknown static init %d\n", staticFn);
    }

    // Check for copy linedefs
    for(i = -1; (i = P_FindSectorFromLineArg0(line, i)) >= 0;)
    {
        const sector_t *srcsec = &sectors[i];

        if(copyFloor && !fsec->srf.floor.slope && srcsec->srf.floor.slope)
            P_CopySlope(*srcsec, *fsec, surf_floor);

        if(copyCeiling && !fsec->srf.ceiling.slope && srcsec->srf.ceiling.slope)
            P_CopySlope(*srcsec, *fsec, surf_ceil);
    }

    line->special = 0;
}

// ============================================================================
//
// Various utilities related to slopes
//

//
// P_GetZAt
//
// Returns the height of the sloped plane at (x, y) as a fixed_t
//
fixed_t P_GetZAt(const pslope_t *slope, fixed_t x, fixed_t y)
{
    fixed_t dist = FixedMul(x - slope->o.x, slope->d.x) + FixedMul(y - slope->o.y, slope->d.y);

    return slope->o.z + FixedMul(dist, slope->zdelta);
}

//
// P_GetZAtf
//
// Returns the height of the sloped plane at (x, y) as a float
//
float P_GetZAtf(const pslope_t *slope, float x, float y)
{
    float dist = (x - slope->of.x) * slope->df.x + (y - slope->of.y) * slope->df.y;
    return slope->of.z + (dist * slope->zdeltaf);
}

//
// P_DistFromPlanef
//
float P_DistFromPlanef(const v3float_t *point, const v3float_t *pori, const v3float_t *pnormal)
{
    return (point->x - pori->x) * pnormal->x + //
           (point->y - pori->y) * pnormal->y + //
           (point->z - pori->z) * pnormal->z;
}

static fixed_t P_DistFromPlane(const v3fixed_t &point, const v3fixed_t &pori, const v3fixed_t &pnormal)
{
    return FixedMul(point.x - pori.x, pnormal.x) + //
           FixedMul(point.y - pori.y, pnormal.y) + //
           FixedMul(point.z - pori.z, pnormal.z);
}

//
// Compares two slopes using playsim compatible fields. It's the playsim-safe counterpart of
// R_CompareSlopes
//
bool P_SlopesEqual(const pslope_t &s1, const pslope_t &s2)
{
    // Apply the same safety epsilon here as in R_CompareSlopes
    static constexpr fixed_t epsilon = FRACUNIT >> 10;

    return &s1 == &s2 || (D_abs(s1.normal.x - s2.normal.x) < epsilon && //
                          D_abs(s1.normal.y - s2.normal.y) < epsilon && //
                          D_abs(s1.normal.z - s2.normal.z) < epsilon && //
                          D_abs(P_DistFromPlane(s2.o, s1.o, s1.normal)) < epsilon);
}
bool P_SlopesEqual(const pslope_t *s1, const pslope_t *s2)
{
    if(!s1 || !s2)
        return false;
    return P_SlopesEqual(*s1, *s2);
}

// Flexible overload which also allows null checks
bool P_SlopesEqual(const sector_t *s1, const sector_t *s2, surf_e surf)
{
    if(!s1 || !s2)
        return false;
    if(s1 == s2)
        return true;
    const surface_t &srf1 = s1->srf[surf];
    const surface_t &srf2 = s2->srf[surf];
    if(!srf1.slope && !srf2.slope)
        return srf1.height == srf2.height;

    // Also cover zero slopes
    if(!srf1.slope)
        return !srf2.slope->zdelta && srf2.slope->o.z == srf1.height;
    if(!srf2.slope)
        return !srf1.slope->zdelta && srf1.slope->o.z == srf2.height;

    return P_SlopesEqual(*srf1.slope, *srf2.slope);
}

// Useful for model sector finder
bool P_SlopesEqualAtGivenHeight(const pslope_t &s1, fixed_t destheight1, const pslope_t &s2)
{
    // Apply the same safety epsilon here as in R_CompareSlopes
    static constexpr fixed_t epsilon = FRACUNIT >> 10;

    // Calculate how the origin would be as if height changed by P_SetSectorHeight
    v3fixed_t s1o = s1.o;
    s1o.z         = destheight1 + s1.surfaceZOffset;

    return &s1 == &s2 || (D_abs(s1.normal.x - s2.normal.x) < epsilon && //
                          D_abs(s1.normal.y - s2.normal.y) < epsilon && //
                          D_abs(s1.normal.z - s2.normal.z) < epsilon && //
                          D_abs(P_DistFromPlane(s2.o, s1o, s1.normal)) < epsilon);
}

bool P_AnySlope(const line_t &line)
{
    if(line.frontsector->srf.floor.slope || line.frontsector->srf.ceiling.slope)
        return true;
    const sector_t *backsector =
        line.intflags & MLI_1SPORTALLINE && line.beyondportalline && line.portal && line.portal->type == R_LINKED ?
            line.beyondportalline->frontsector :
            line.backsector;
    return backsector && (backsector->srf.floor.slope || backsector->srf.ceiling.slope);
}

//
// Get height of a potentially sloped surface
//
fixed_t surface_t::getZAt(fixed_t x, fixed_t y) const
{
    if(slope)
        return P_GetZAt(slope, x, y);
    return height;
}

//
// Check if slope is at least 1:1. Null pointer means no slope.
//
bool P_IsSteep(const pslope_t *slope)
{
    if(!slope)
        return false;
    return D_abs(slope->zdelta) >= FRACUNIT;
}

// EOF
