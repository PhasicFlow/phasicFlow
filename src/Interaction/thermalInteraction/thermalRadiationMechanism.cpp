/*------------------------------- phasicFlow ---------------------------------
      O        C enter of
     O O       E ngineering and
    O   O      M ultiscale modeling of
   OOOOOOO     F luid flow
------------------------------------------------------------------------------
  Copyright (C): www.cemf.ir
  email: hamid.r.norouzi AT gmail.com
------------------------------------------------------------------------------
Licence:
  This file is part of phasicFlow code. It is a free software for simulating
  granular and multiphase flows. You can redistribute it and/or modify it under
  the terms of GNU General Public License v3 or any other later versions.

  phasicFlow is distributed to help others in their research in the field of
  granular and multiphase flows, but WITHOUT ANY WARRANTY; without even the
  implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

-----------------------------------------------------------------------------*/

#include <vector>

#include "streams.hpp"
#include "thermalRadiationMechanism.hpp"
#include "thermalWallKernels.hpp"
#include "johnsonParticleRDF.hpp"

namespace pFlow
{

namespace
{

using policy = Kokkos::RangePolicy<
    pFlow::DefaultExecutionSpace,
    Kokkos::Schedule<Kokkos::Dynamic>,
    Kokkos::IndexType<pFlow::uint32>>;

/// Stefan-Boltzmann constant [W/(m2 K4)]
constexpr real stefanBoltzmann = 5.670374419e-8;

template<typename T>
deviceViewType1D<T> toDevice(const std::vector<T>& h, const word& name)
{
    deviceViewType1D<T> d(name, h.size());

    auto m = Kokkos::create_mirror_view(d);

    for (size_t i = 0; i < h.size(); ++i) m(i) = h[i];

    Kokkos::deep_copy(d, m);

    return d;
}

} // anonymous

namespace thermalRadiationKernels
{

/// Lower grid index and weight of x in grid[off, off + n), clamped: the
/// result of thermalWallKernels::bracket by bisection, for the 56 rows
/// of the distance grid
INLINE_FUNCTION_HD
void bracketBisect(
    const deviceViewType1D<real>&   tab,
    uint32                          off,
    uint32                          n,
    real                            x,
    uint32&                         i0,
    real&                           w)
{
    if (x <= tab(off))
    {
        i0 = 0;
        w  = real(0);
        return;
    }

    if (x >= tab(off + n - 1))
    {
        i0 = n - 2;
        w  = real(1);
        return;
    }

    // tab(off + lo) <= x < tab(off + hi)
    uint32 lo = 0, hi = n - 1;

    while (hi - lo > 1)
    {
        const uint32 mid = (lo + hi)/2;

        if (tab(off + mid) <= x) lo = mid;
        else hi = mid;
    }

    i0 = lo;
    w  = (x - tab(off + lo)) / (tab(off + lo + 1) - tab(off + lo));
}

/**
 * @brief Particle-particle distribution factor D_ij of Johnson et al.
 * (2021), interpolated linearly in particle emissivity, solid fraction
 * and distance.
 *
 * @details
 * tab holds the grids then the values of johnsonParticleRDF:
 * [epsP(nEp), solidFrac(nSf), dist(nDist), rdf]. Values outside a grid
 * are clamped to its ends, except the distance: beyond the last row
 * D_ij is zero, and below two radii (an overlap) the contact row is
 * used.
 *
 * @param xi Centre-to-centre distance in particle radii.
 */
INLINE_FUNCTION_HD
real particleRDF(
    const deviceViewType1D<real>&   tab,
    uint32                          nEp,
    uint32                          nSf,
    uint32                          nDist,
    real                            epsP,
    real                            solidFrac,
    real                            xi)
{
    const uint32 offSf   = nEp;
    const uint32 offDist = offSf + nSf;
    const uint32 offRdf  = offDist + nDist;

    if (xi > tab(offDist + nDist - 1)) return real(0);

    uint32 iP, iS, iD;
    real   wP, wS, wD;

    thermalWallKernels::bracket(tab, 0,     nEp, epsP,      iP, wP);
    thermalWallKernels::bracket(tab, offSf, nSf, solidFrac, iS, wS);
    bracketBisect(tab, offDist, nDist, xi, iD, wD);

    real D = real(0);

    for (uint32 a = 0; a < 2; ++a)
    {
        const real fa = a ? wP : real(1) - wP;

        for (uint32 c = 0; c < 2; ++c)
        {
            const real fc = c ? wD : real(1) - wD;

            for (uint32 e = 0; e < 2; ++e)
            {
                const real fe = e ? wS : real(1) - wS;

                const uint32 k = ((iP + a)*nDist + iD + c)*nSf + iS + e;

                D += fa*fc*fe*tab(offRdf + k);
            }
        }
    }

    return D;
}

/**
 * @brief Eq. 1 of Johnson et al. (2021) for the pair (i, j): adds
 * -q_ij to Q[j] and returns q_ij, the heat into particle i, which the
 * caller adds to Q[i] once for all the pairs of i. A pair beyond range
 * mean radii returns zero.
 *
 * @param sigmaPi Stefan-Boltzmann constant times pi, passed in so that
 * no host constant is read on the device.
 */
INLINE_FUNCTION_HD
real exchangePair(
    uint32                          i,
    uint32                          j,
    const deviceViewType1D<realx3>& pos,
    const deviceViewType1D<real>&   diameter,
    const deviceViewType1D<real>&   temperature,
    const deviceViewType1D<real>&   emissivity,
    const deviceViewType1D<real>&   fluidAlpha,
    const deviceViewType1D<real>&   tab,
    uint32                          nEp,
    uint32                          nSf,
    uint32                          nDist,
    real                            range,
    real                            sigmaPi,
    const deviceViewType1D<real>&   Q)
{
    const real dx = pos[i].x() - pos[j].x();
    const real dy = pos[i].y() - pos[j].y();
    const real dz = pos[i].z() - pos[j].z();
    const real distSq = dx*dx + dy*dy + dz*dz;

    // Mean radius: the tables are for equal spheres
    const real Rm  = real(0.25)*(diameter[i] + diameter[j]);
    const real cut = range*Rm;

    if (distSq > cut*cut) return real(0);

    const real eps = real(0.5)*(emissivity[i] + emissivity[j]);

    const real solidFrac =
        real(1) - real(0.5)*(fluidAlpha[i] + fluidAlpha[j]);

    const real D = particleRDF(
        tab, nEp, nSf, nDist, eps, solidFrac, pFlow::sqrt(distSq)/Rm);

    if (D <= real(0)) return real(0);

    // sigma eps A of Eq. 1, eps A the mean of the two particles
    const real g = real(0.5)*sigmaPi*(
        emissivity[i]*diameter[i]*diameter[i] +
        emissivity[j]*diameter[j]*diameter[j]);

    const real Ti2 = temperature[i]*temperature[i];
    const real Tj2 = temperature[j]*temperature[j];

    const real q = g*D*(Tj2*Tj2 - Ti2*Ti2);

    Kokkos::atomic_add(&Q[j], -q);

    return q;
}

} // thermalRadiationKernels

//----------------------------- private methods -------------------------------

bool thermalRadiationMechanism::updateStep()
{
    bool updateThisStep = (stepCounter_ % radUpdateInterval_ == 0);
    stepCounter_++;

    return updateThisStep;
}

//----------------------------- constructors ----------------------------------

thermalRadiationMechanism::thermalRadiationMechanism(
    const dictionary&               thermoDict,
    const box&                      domainBox,
    real                            maxDiameter,
    const deviceViewType1D<realx3>& pos,
    const pFlagTypeDevice&          flags)
{
    radUpdateInterval_ =
        thermoDict.getValOrSetMax<uint32>("radUpdateInterval", 1);

    range_ = thermoDict.getValOrSet<real>("radiationRange", real(8.0));

    using namespace johnsonParticleRDF;

    if (range_ < dist[0] || range_ > dist[nDist - 1])
    {
        fatalErrorInFunction
            << "Need " << dist[0] << " <= radiationRange <= "
            << dist[nDist - 1] << " (particle radii)." << endl;
        fatalExit;
    }

    // Grids then values, as particleRDF reads them
    std::vector<real> tab;

    tab.insert(tab.end(), epsP, epsP + nEp);
    tab.insert(tab.end(), solidFrac, solidFrac + nSf);
    tab.insert(tab.end(), dist, dist + nDist);
    tab.insert(tab.end(), rdf, rdf + nEp*nDist*nSf);

    rdfTable_ = toDevice(tab, "johnsonParticleRDF");

    // The longest pair: range radii of the largest particle
    const real cellSize = range_*real(0.5)*maxDiameter;

    REPORT(1) << "  Radiation: distance-based, range " << range_
        << " radii, search cell size " << cellSize << " m" << END_REPORT;

    mapper_ = makeUnique<mapperNBS>(
        domainBox,
        cellSize,
        pos,
        flags,
        true,
        true);
}

//---------------------------- public methods ---------------------------------

void thermalRadiationMechanism::exchange(
    const pFlagTypeDevice&          flags,
    const deviceViewType1D<realx3>& pos,
    const deviceViewType1D<real>&   diameter,
    const deviceViewType1D<real>&   temperature,
    const deviceViewType1D<real>&   emissivity,
    const deviceViewType1D<real>&   fluidAlpha,
    deviceViewType1D<real>          Q_rpp)
{
    if (!updateStep())
    {
        return;
    }

    // Built on the step it is swept, for the reason given in
    // thermalInteraction.hpp
    bool boxChanged = false;

    if (!mapper_->build(pos, flags, boxChanged))
    {
        fatalErrorInFunction
            << "[thermalRadiationMechanism] mapperNBS failed to build."
            << endl;
        fatalExit;
    }

    // Rebuilt from zero on update steps only
    Kokkos::deep_copy(Q_rpp, real(0));

    // Constants as locals, so that the device lambda captures them
    const real   range   = range_;
    const real   sigmaPi = stefanBoltzmann*Pi;
    const uint32 nEp     = johnsonParticleRDF::nEp;
    const uint32 nSf     = johnsonParticleRDF::nSf;
    const uint32 nDist   = johnsonParticleRDF::nDist;

    auto tab = rdfTable_;

    auto r = flags.activeRange();

    auto cellIter    = mapper_->getCellIterator();
    auto searchCells = mapper_->getSearchCells();

    Kokkos::parallel_for(
        "thermalRadiationMechanism::exchange",
        policy(r.start(), r.end()),
        KOKKOS_LAMBDA(uint32 i)
        {
            if (!flags(i))
            {
                return;
            }

            int32x3 currentCell = searchCells.pointIndex(pos[i]);

            // The 13 neighbour cells of the half stencil; a pair in two
            // cells is met once, from the cell of one of them
            constexpr int32 ox[13] =
                {-1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0,  0,  0};
            constexpr int32 oy[13] =
                {-1, -1, -1,  0,  0,  0,  1,  1,  1, -1, -1, -1,  0};
            constexpr int32 oz[13] =
                {-1,  0,  1, -1,  0,  1, -1,  0,  1, -1,  0,  1, -1};

            // Heat into i from the pairs met here, added to Q_rpp[i]
            // once: one atomic per particle instead of one per pair
            real qi = real(0);

            uint32 j = mapperNBS::CellIterator::NoPos;

            // same cell, each pair once
            if (searchCells.inCellRange(currentCell))
            {
                j = cellIter.start(
                    currentCell.x(), currentCell.y(), currentCell.z());

                while (j != mapperNBS::CellIterator::NoPos)
                {
                    if (i < j)
                    {
                        qi += thermalRadiationKernels::exchangePair(
                            i, j, pos, diameter, temperature, emissivity,
                            fluidAlpha, tab, nEp, nSf, nDist, range,
                            sigmaPi, Q_rpp);
                    }

                    j = cellIter.next(j);
                }
            }

            // neighbour cells
            for (uint32 ni = 0; ni < 13; ++ni)
            {
                int32x3 neighborCell(
                    currentCell.x() + ox[ni],
                    currentCell.y() + oy[ni],
                    currentCell.z() + oz[ni]);

                if (searchCells.inCellRange(neighborCell))
                {
                    j = cellIter.start(
                        neighborCell.x(),
                        neighborCell.y(),
                        neighborCell.z());

                    while (j != mapperNBS::CellIterator::NoPos)
                    {
                        qi += thermalRadiationKernels::exchangePair(
                            i, j, pos, diameter, temperature, emissivity,
                            fluidAlpha, tab, nEp, nSf, nDist, range,
                            sigmaPi, Q_rpp);

                        j = cellIter.next(j);
                    }
                }
            }

            if (qi != real(0))
            {
                Kokkos::atomic_add(&Q_rpp[i], qi);
            }
        });

    Kokkos::fence();
}

//+ + + + + + + + + + + + + + + + + + + + + + + + + + + + + + + + + + + + + + +

} // pFlow
