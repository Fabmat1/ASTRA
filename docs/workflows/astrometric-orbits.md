# Astrometric Orbits

Gaia DR4 publishes the individual astrometric measurements behind every
source: the *epoch astrometry*. A star with an unseen companion wobbles about
the system's barycentre, and with 5.5 years of Gaia data that wobble can be
fitted as a Keplerian orbit of the photocentre. **Star Detail > Astrometric
Orbit** fetches the measurements, shows them, and searches them for orbits.

## What Gaia measures

Gaia scans the sky and measures one coordinate per transit of a star across
its focal plane: the position *along the scan direction* (the abscissa *w*,
in mas, in a tangent plane at the reference point α₀, δ₀). The position across
the scan is roughly a hundred times less precise and is not used. Each transit
therefore constrains the star to a line on the sky, not to a point.

The archive gives the abscissa for each CCD of the transit (sky mapper and
AF1 to AF9). ASTRA keeps the CCDs that Gaia's own astrometric solution used
and averages them, weighted by their errors, into one measurement per transit.
The CCDs of a transit share the attitude and calibration errors, so their
scatter is not independent noise. This is why the orbit fit adds a
per-transit *jitter* in quadrature (on by default).

Times are barycentric TCB, as in the archive. Each transit also carries its
scan angle θ (the abscissa changes with α\* as sin θ and with δ as cos θ) and
the along-scan parallax factor.

## Getting the data

- **Fetch from Gaia archive** downloads the star's epoch astrometry from the
  ESA archive through DataLink (`EPOCH_ASTROMETRY`). This needs the star's
  Gaia **DR4** source id. Most DR3 ids carry over unchanged; for the others,
  update the star's id first.
- **Import VOTable…** reads an epoch-astrometry VOTable you downloaded, or the
  DR4 pre-release file, which holds twelve sources. ASTRA picks the star's own
  source and asks when the file has several sources and none matches.

Fetching again replaces the data and keeps the transits you excluded.

## The sky plot

With an orbit selected, the plot shows the photocentre's orbit about the
barycentre (+) as seen on the sky. East is to the left, so Δα cos δ grows to
the left. The plot also shows:

- **Transits**: each one is a bar along its scan direction, ±1σ long
  including the jitter, coloured by epoch. The bar sits at the orbit's
  position at that time, moved along the scan by the transit's residual. The
  short line across the bar is the measured constraint itself: the transit
  only says that the star lies somewhere on that line. A thin line joins the
  bar to the model position.
- **2-D positions**: Gaia scans a star from almost the same direction during
  one visit (a few transits within a day or two), so a single visit cannot
  give a 2-D position; its error ellipse is a line. The **window** combines
  the transits within that many days into one position (Δα\*, Δδ) with its
  full covariance, drawn as the 1σ error ellipse. Within the window the fitted
  orbital motion is taken out, so the position refers to the window's mean
  time. *auto* uses a tenth of the period (4 to 120 days). Windows whose scan
  angles still cannot separate the two directions (ellipse axis ratio above
  10) stay 1-D. The **Visits (RA/Dec)** tab lists every position with σ(Δα\*),
  σ(Δδ), the correlation ρ and the ellipse.
- **Orbit geometry**: the line of nodes (solid), the line of apsides through
  periastron (dotted), an arrow showing the direction of motion, and 40
  orbits drawn from the posterior (faint).

Without a selected orbit, the plot shows the residuals from the single-star
model (position, parallax and proper motion).

The tabs underneath show the **along-scan** residuals over time, the orbital
signal over time or over orbital phase (× marks the model at each transit),
and the **period search**. The **Transits** tab lists every transit; untick
one to leave it out of later fits.

## Finding orbits

**Find orbits** runs the search over the period range you set (default 2 days
to four times the baseline). Periods longer than the 5.5-year baseline are
allowed but poorly constrained.

The model is the one Gaia uses: position, parallax, proper motion and a
pseudo-colour term (with Gaia's prior on it), plus the orbit in Thiele-Innes
form. For a given period, eccentricity and periastron time, every other
parameter enters linearly and is integrated out exactly. The sampler only has
to explore period, eccentricity, phase and jitter:

1. A circular-orbit periodogram on a fine frequency grid finds the candidate
   periods. This step is exact, because a circular orbit is linear in its
   phase.
2. Importance sampling from the prior mixed with those peaks maps the whole
   posterior. Each period mode gets its share of the posterior as its
   **probability**.
3. An affine-invariant ensemble MCMC runs in each mode. For every sample, the
   linear parameters are drawn from their exact conditional distribution.

Each mode is one **possible solution**. Solutions can be aliases or harmonics
of each other; their probabilities say how much the data prefer one over the
other.

Priors: log-uniform period, uniform eccentricity below the maximum, uniform
phase, log-uniform jitter, flat in the Thiele-Innes constants (as in the Gaia
non-single-star processing).

**Effort**: *Quick* takes a second or two, *Standard* a few seconds,
*Thorough* up to half a minute.

## Reading a solution

For each solution, the parameter table gives the median with errors to the
15.87 and 84.13 % quantiles, and the value of the **orbit shown**: the
posterior draw closest to the medians, which the plots draw. It is one
consistent orbit, unlike the medians taken one parameter at a time, and unlike
the maximum of the posterior density it does not jump around: with a weak
orbit that maximum often sits in a thin corner at the largest eccentricity
that holds little of the posterior. ΔBIC is still that of the best-fitting
orbit.

| Parameter | Meaning |
|---|---|
| P [d], e, T_p [BJD TCB] | period, eccentricity, time of periastron |
| a₀ [mas] | semi-major axis of the **photocentre** orbit |
| i, ω, Ω [deg] | inclination, argument of periastron, ascending node. Ω is given in 0 to 180°; astrometry alone cannot tell (ω, Ω) from (ω+180°, Ω+180°); a joint fit with RVs can (see below) |
| A, B, F, G [mas] | Thiele-Innes constants |
| ϖ, μα\*, μδ, Δα\*, Δδ | parallax, proper motion and offset at J2017.5 |
| σ_jit [mas] | per-transit jitter |
| f(M) [M☉] | astrometric mass function (a₀/ϖ)³ / P[yr]² |
| M₂ if dark [M☉] | companion mass for the primary mass M₁ you enter, if the companion contributes no light |

**ΔBIC** compares the orbit with a single star (both with their own jitter).
Above 10 is strong evidence for the orbit, below 0 favours a single star.
A run adopts its most probable solution when ΔBIC exceeds 10 and the star has
no adopted solution yet. **Adopt** changes the adopted solution, and
**Delete run** removes a run.

The mass function holds for the photocentre. With a luminous companion the
photocentre orbit is smaller than the primary's orbit, so the dark-companion
mass is a lower limit.

## With radial velocities

**Fit with RVs** searches the epoch astrometry and the star's radial
velocities together. Both data sets share P, e and T_p; K, γ and ω come from
the RVs, the inclination, the node and a₀ from the astrometry. No RV orbit is
needed: a χ² landscape of both data sets gives candidate periods within the
period range, each is polished and sampled, and every period mode becomes a
solution with its probability. If the star has a best RV fit, its orbit is
tried as one more candidate.

The landscape works like the RV fit's **χ² landscape**: every period cell
adds the circular astrometric orbit to the RVs' bounded cell fit (eccentric
when there are at least seven velocities).

**RV amplitude** bounds K₁ and K₂, again as in the RV χ² landscape: at most
that many times the span of the measured velocities (default 1.5), with γ
within that amplitude of them. Without a bound, a few RVs can be fitted by a
very eccentric orbit whose periastron spike of thousands of km/s falls between
the points. RVs that cover only a small part of a long orbit span much less
than 2K, so in each solution the bound is never below twice the K that its
astrometric orbit implies for a dark companion. When the K posterior reaches
the bound, the verdict says so: the RVs do not constrain the amplitude, and
the bound shapes K, D and the masses. Raise it if you know the RVs only catch
the orbit near a velocity extreme.

All unflagged RVs are used. Points of the companion (component 2) make it an
SB2: they follow the same orbit with −K₂, and K₂/K₁ is fitted too.

**RV weight** w scales the RVs in the joint likelihood, ln L = ln L_astrometry
+ w ln L_RV. Each data set fits its own jitter, which already balances the two,
so 1 is the right value unless you want to see how much the solution leans on
one data set.

The runs are stored as solutions marked *RV+astrom.*; the **Radial velocity**
tab shows the RVs folded on the selected one, the companion's dashed.

Each solution's RV orbit is also added to the star's RV curve as an ordinary
eccentric RV fit, method `rv_astrometry#<rank>`, so it shows with the RV points
and fits like any other. It takes P, e, K₁, K₂, γ, ω and the periastron phase of
the orbit shown, the curve the **Radial velocity** tab draws, with the 15.9 to
84.1 % ranges as errors. When the run's most probable solution is adopted and
the star has no best RV fit yet, its RV fit becomes the best one. **Delete
run** deletes these RV fits too.

This is how to get inclinations for long-period RV binaries, where the light
curve has no eclipse to offer. The parameter table adds:

| Parameter | Meaning |
|---|---|
| K, γ, ω (RV) | RV semi-amplitude, systemic velocity, argument of periastron |
| ω_ast − ω_RV | difference between the astrometric and the RV ω, modulo 180°. Close to 0 when the astrometric signal is the RV orbit; a clear offset means it is not the same orbit |
| Ω (0-360°) | the node over the full circle: the RV ω decides between Ω and Ω+180° (assuming the photocentre moves with the RV star) |
| a₁ sin i | the RV star's projected orbit |
| a₀ if dark | the photocentre orbit expected for a dark companion, a₁ ϖ |
| D | a₀ / a₀(dark): 1 for a dark companion, below 1 when the companion contributes light |
| f(M) RV | the spectroscopic mass function |
| M₂ (RV + astrometric i) | SB1: the companion mass from the RV mass function and the astrometric inclination, for the M₁ entered. It does not depend on the companion's light |
| K₂, q = M₂/M₁ | SB2: the companion's semi-amplitude and the mass ratio K₁/K₂ |
| M₁, M₂ (SB2 + i) | SB2: both dynamical masses, M₁,₂ sin³i = 1.0361·10⁻⁷ (1−e²)^1.5 (K₁+K₂)² K₂,₁ P |
| Companion G-band light fraction | SB2: β = f (1 − D) with f = M₂/(M₁+M₂), from the photocentre's size against the RV star's orbit |

ΔBIC of a joint solution answers a narrower question than in the search: is
there an astrometric orbit at the RV orbit (four extra parameters, A, B, F, G)?
The verdict also gives the corresponding p-value. A joint solution is adopted
when its ΔBIC exceeds 10, unless an orbit with a different period (more than
5 %) is adopted.

## In the star table

The adopted solution is copied to the star as `astrom_*` fields (period, e,
T_p, a₀, i, ω, Ω, parallax and mass function, each with errors), together with
`astrom_delta_bic`, `astrom_n_transits` (set whenever the star has epoch
astrometry) and `astrom_best_delta_bic` (the best ΔBIC of the latest search,
adopted or not). The **Astrometric Orbit** column preset shows the main ones.

## Many stars at once

**Analysis > Calculate Astrometric Solutions** searches all, the filtered or
the selected stars of a project. It downloads the DR4 epoch astrometry of
stars that have none stored (several stars per archive request, a few requests
at a time) and searches each star as soon as its transits arrive. Results are
stored as they come in, so cancelling keeps what is finished.

- **Effort**: the sampler settings, as in the single-star window. Quick
  takes one to two seconds per star.
- **Skip stars already searched**: leaves out stars that have a search run.
- **Download stored epoch astrometry again**: replaces stored transits; your
  transit exclusions are kept.
- **Adopt significant orbits**: adopts the most probable solution when its
  ΔBIC exceeds 10 and the star has no adopted orbit yet.

The report groups the stars: orbit adopted, significant but not adopted, weak
orbit (0 < ΔBIC ≤ 10), single star preferred (ΔBIC ≤ 0), no DR4 epoch
astrometry, too few transits, and failures. In the star table, the
**Astrometric Orbit** column preset shows the adopted orbit and the best ΔBIC
of the latest search: below 0 the single-star model fits better.

## Agents and Python

The agent tools are `fetch_astrometry`, `import_astrometry_votable`,
`get_astrometry` (transits, single-star solution with correlations, 2-D
positions with covariances), `run_astrometry_mcmc` (a job; poll it with
`get_job`; `with_rv: true` runs the joint search with the RVs, `rv_weight`
sets w, `k_max_factor` the RV amplitude bound, `rv_search: false` only
refines the best RV orbit), `list_astrometry_fits`, `set_best_astrometry_fit`,
`delete_astrometry_fit` and `set_astrometry_transits_active`.

```python
import astra
s = astra.open().star("Gaia BH3")
ea = s.astrometry()          # one row per transit; source metadata in ea.attrs
orbits = s.astrometry_fits() # solutions, adopted first; posterior draws in ["results"]
```
