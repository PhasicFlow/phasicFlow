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

#ifndef pFlow_thermalRadiationMechanism_hpp
#define pFlow_thermalRadiationMechanism_hpp

#include "dictionary.hpp"
#include "box.hpp"
#include "mapperNBS.hpp"

namespace pFlow
{

/**
 * @brief Particle-particle radiation by the distance based
 * approximation of Johnson et al. (2021): each pair of particles within
 * radiationRange exchanges radiation, on the DEM side.
 *
 * @details
 * By their Eq. 1, the pair (i, j) exchanges
 * \f[
 *   q_{ij} = \varepsilon A \sigma D_{ij} \left( T_j^4 - T_i^4 \right)
 * \f]
 * into particle i, and -q_ij into particle j, so the exchange
 * conserves energy exactly (their Section 3.1). D_ij is the
 * particle-particle distribution factor of their Table A
 * (johnsonParticleRDF), interpolated linearly in emissivity, solid
 * fraction and distance; a pair that overlaps is taken at contact, 2
 * radii (their Section 2.1.4). With enableWallRadiation, the
 * particle-wall term of thermalWallMechanism is their Eq. 2; the
 * radiation a particle emits is absorbed by the particles and the
 * wall, so their distribution factors add up to about one (their
 * Section 3.1).
 *
 * The gas is transparent: it neither emits nor absorbs. Wang and Shen
 * (2025, Section 2.2.4) note that particle-gas radiation is typically
 * excluded in CFD-DEM of dense gas-solid reacting flow.
 *
 * In a CFD-coupled run, PhasicFlowPlus sends fluidAlpha before the DEM
 * steps of each CFD step, so the first update of a run or a restart
 * already sees the solid fraction of the CFD cells.
 *
 * Choices of this code, outside the scope of the tables:
 *   - The solid fraction of a pair is 1 - (alpha_i + alpha_j)/2, with
 *     alpha the fluid volume fraction at each particle (fluidAlpha:
 *     from the CFD cells in a coupled run, the ambient value of
 *     fluidProperties in a standalone run). Johnson et al. (2021,
 *     Section 5) say the solid fraction must be calculated locally
 *     and at each radiation time step when it is not uniform; the
 *     mean of the two particles keeps D_ij = D_ji. Values outside
 *     0.25-0.64 are clamped to the table ends, as is the emissivity
 *     outside 0.65-0.86; the clamp applies to the table look-up only.
 *   - The tables are for equal spheres of equal emissivity. For a pair
 *     of different spheres the distance is scaled by the mean radius
 *     and eps A by the mean of eps_i A_i and eps_j A_j, which keeps the
 *     exchange pairwise; for equal spheres both are exactly Eq. 1. For
 *     very different emissivities this mean does not vanish when one
 *     of them goes to zero.
 *   - q_ij is computed on update steps (radUpdateInterval) from the
 *     positions and temperatures of that step, and held until the
 *     next update. Johnson et al. (2021, Section 5) choose this
 *     radiation time step by running with successively smaller values
 *     until the results stop changing; they used 0.001 s for a dense
 *     granular flow and note that a fluidized bed needs a much smaller
 *     value.
 *   - As in the other thermal sweeps, the cell list holds the particles
 *     of the domain only, so pairs across a periodic boundary are not
 *     found.
 *
 * Keys of thermoPhysicalInteraction (defaults and sources):
 *   - enableRadiation: switches this model on.
 *   - radUpdateInterval 1 (optional): DEM steps between updates.
 *   - radiationRange 8 (optional): largest centre distance of a pair in
 *     particle radii, at most 30 (the last row of Table A); it only
 *     caps the cost, which grows with its cube. Table A is zero beyond
 *     the distance that holds 99.9% of the exchange (their Table 4):
 *     6.6-6.7 radii at solid fraction 0.64, 8.7-8.9 at 0.55, 12.1-12.5
 *     at 0.45, 17.8-18.4 at 0.35 and 28.2-29.9 at 0.25. The default
 *     keeps nearly all of the exchange in dense beds and less in looser
 *     ones; 30 keeps the whole table.
 *
 * @cite Johnson, E., Tari, I., Baker, D., 2021. Radiative heat transfer
 * in the discrete element method using distance based approximations.
 * Powder Technol. 380, 164-182.
 * @cite Wang, S., Shen, Y., 2025. CFD-DEM modelling of dense gas-solid
 * reacting flow: Recent advances and challenges. Prog. Energy
 * Combust. Sci. 109, 101221.
 */
class thermalRadiationMechanism
{
private:

    //- private members

        /// Largest centre distance of a pair [radii]
        real                    range_ = 8.0;

        uint32                  radUpdateInterval_ = 1;

        uint32                  stepCounter_ = 0;

        /// Grids then values of johnsonParticleRDF
        deviceViewType1D<real>  rdfTable_;

        /// Own cell list, its cell as large as the range, built on
        /// update steps only
        uniquePtr<mapperNBS>    mapper_ = nullptr;

    //- private methods

        /// True on update steps; counts the step
        bool updateStep();

public:

    //- constructors

        /// @param domainBox Search box of the particles
        /// @param maxDiameter Largest particle diameter [m]
        thermalRadiationMechanism(
            const dictionary&               thermoDict,
            const box&                      domainBox,
            real                            maxDiameter,
            const deviceViewType1D<realx3>& pos,
            const pFlagTypeDevice&          flags);

        ~thermalRadiationMechanism() = default;

    //- public methods

        /// @brief On update steps, zeroes Q_rpp and adds the exchange of
        /// every pair within radiationRange to both particles; otherwise
        /// a no-op (Q_rpp keeps its value).
        void exchange(
            const pFlagTypeDevice&          flags,
            const deviceViewType1D<realx3>& pos,
            const deviceViewType1D<real>&   diameter,
            const deviceViewType1D<real>&   temperature,
            const deviceViewType1D<real>&   emissivity,
            const deviceViewType1D<real>&   fluidAlpha,
            deviceViewType1D<real>          Q_rpp);

}; // thermalRadiationMechanism

} // pFlow

#endif // pFlow_thermalRadiationMechanism_hpp
