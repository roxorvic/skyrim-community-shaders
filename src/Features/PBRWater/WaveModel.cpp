#include "WaveModel.h"
#include "WaveModelMath.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace PBRWaterModel
{
	using namespace Math;

	namespace
	{
		constexpr float Omega0 = static_cast<float>(TwoPi / LoopPeriod);
		constexpr float JonswapGamma = 3.3f;
		// Pierson-Moskowitz's Phillips constant times Goda's A_gamma = 1 - 0.287 ln gamma, so the peak enhancement keeps PM's energy (open sea).
		// Mirrors OceanSpectrum.hlsli OceanJonswapAlpha and PBRWater.hlsli FetchEnergyGain.
		const float JonswapAlpha = 0.0081f * (1.0f - 0.287f * std::log(JonswapGamma));
		constexpr float BandMargin = 0.9999f;

		double Wrap(double phase)
		{
			phase = std::fmod(phase, TwoPi);
			return phase < 0.0 ? phase + TwoPi : phase;
		}

		/// One wave's height as a factor on the sea's: a group envelope times a Rayleigh draw per wave, varying along the
		/// crest over the crest length. The factor on wave `index` running to the waterline point (x, y). Mirrors PBRWater::ShoreSet.
		/// Two value-noise lattices turned against each other and the axes, averaged at one noise's contrast. Mirrors
		/// ShoreWaves.hlsli ShoreSetNoise.
		float ShoreSetNoise(float x, float y)
		{
			const float a = ValueNoise(0.8f * x - 0.6f * y, 0.6f * x + 0.8f * y);
			const float b = ValueNoise(-0.28f * x - 0.96f * y + 19.7f, 0.96f * x - 0.28f * y + 19.7f);
			return 0.5f + (a + b - 1.0f) * 0.70710678f;
		}

		float ShoreSet(const ShoreParams& p, float x, float y, float index)
		{
			const float crest = std::max(p.crestLength * p.deepLength, 1.0f);
			const float group = std::clamp(ShoreSetNoise(x / (3.0f * crest) + index * 0.13f, y / (3.0f * crest) + index * 0.07f), 0.0f, 1.0f);
			const float seedX = Hash12(index, 3.7f) * 61.0f;
			const float seedY = Hash12(index, 11.3f) * 61.0f;
			const float u = std::clamp(0.5f + 1.7f * (ShoreSetNoise(x / crest + seedX, y / crest + seedY) - 0.5f), 0.03f, 0.97f);
			const float rayleigh = std::sqrt(-std::log(1.0f - u)) * 1.128379f;
			return std::clamp(1.0f + p.setVariation * ((0.6f + 0.8f * group) * rayleigh - 1.0f), 0.1f, ShoreSetCeiling);
		}

		// ---- Shared with OceanSpectrum.hlsli: keep the two in sync ----

		uint32_t HashU(uint32_t x)
		{
			x ^= x >> 16;
			x *= 0x7feb352du;
			x ^= x >> 15;
			x *= 0x846ca68bu;
			x ^= x >> 16;
			return x;
		}

		/// ln(Gamma(x)) for x >= 1 (Stirling series after shifting x above 7).
		float LogGamma(float x)
		{
			float product = 1.0f;
			for (int i = 0; i < 6 && x < 7.0f; ++i) {
				product *= x;
				x += 1.0f;
			}
			const float z = 1.0f / (x * x);
			return (x - 0.5f) * std::log(x) - x + 0.9189385f + (0.0833333f - z * (0.00277778f - z * 0.000793651f)) / x - std::log(product);
		}

		/// Normalisation of the cos^2s(theta/2) spreading function over [-pi, pi] (Longuet-Higgins 1963).
		float SpreadingNorm(float s)
		{
			return std::exp((2.0f * s - 1.0f) * 0.6931472f - 1.1447299f + 2.0f * LogGamma(s + 1.0f) - LogGamma(2.0f * s + 1.0f));
		}

		/// D(theta) = Q(s) cos^2s(theta / 2), written with cos(theta) = cosAngle.
		float Spreading(float cosAngle, float s)
		{
			return SpreadingNorm(s) * std::pow(std::max(0.5f + 0.5f * cosAngle, 0.0f), s);
		}

		/// Mitsuyasu et al. (1975) spreading exponent: narrowest at the spectral peak, wider away from it.
		float MitsuyasuExponent(float omega, float peak, float spreadPeak)
		{
			const float x = omega / peak;
			const float s = x <= 1.0f ? spreadPeak * x * x * x * x * x : spreadPeak * std::pow(x, -2.5f);
			return std::clamp(s, 1.0f, 60.0f);
		}

		/// JONSWAP spectral density S(omega) in m^2 s (Hasselmann et al. 1973).
		float Jonswap(float omega, float peak, float alpha, float gamma)
		{
			const float sigma = omega <= peak ? 0.07f : 0.09f;
			const float d = omega - peak;
			const float r = std::exp(-d * d / (2.0f * sigma * sigma * peak * peak));
			const float p = peak / omega;
			const float p2 = p * p;
			const float o2 = omega * omega;
			return alpha * G * G / (o2 * o2 * omega) * std::exp(-1.25f * p2 * p2) * std::pow(gamma, r);
		}

		// ---- end of shared code ----

		/// Variance m0 of a JONSWAP spectrum, integrated over omega from `lowRatio` to `highRatio` times its peak (log-spaced midpoint rule).
		double JonswapVariance(float peak, float alpha, float gamma, double lowRatio, double highRatio)
		{
			constexpr int Samples = 512;
			const double lo = std::log(lowRatio * peak), hi = std::log(highRatio * peak);
			double w0 = std::exp(lo);  // each step's upper node is the next one's lower: exp'd once
			double m0 = 0.0;
			for (int i = 0; i < Samples; ++i) {
				const double w1 = std::exp(lo + (hi - lo) * (i + 1) / Samples);
				m0 += Jonswap(static_cast<float>(0.5 * (w0 + w1)), peak, alpha, gamma) * (w1 - w0);
				w0 = w1;
			}
			return m0;
		}

		/// a + (b - a) t
		float Mix(float a, float b, float t)
		{
			return a + (b - a) * t;
		}

		/// Whether the sea state carries a swell at all.
		bool HasSwell(const SpectrumParams& params)
		{
			return params.swellHeight > 0.01f && params.swellPeriod > 1.0f;
		}

		/// Height spectrum along wavenumber magnitude k (rad/m), directions integrated: S(omega) d(omega)/dk.
		float BandDensity(const OceanSpectrum& s, float k)
		{
			const float omega = std::sqrt(G * k);
			float density = Jonswap(omega, s.peakOmega, JonswapAlpha, JonswapGamma) * s.heightScale * s.heightScale;
			if (s.swellAlpha > 0.0f)
				density += Jonswap(omega, s.swellPeak, s.swellAlpha, s.swellGamma);
			return density * G / (2.0f * omega);
		}

		// ---- CPU FFT (same Stockham radix-2 kernel as OceanFFTCS.hlsl) ----

		struct Complex
		{
			float re, im;
		};

		Complex Mul(Complex a, Complex b) { return { a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re }; }
		Complex Add(Complex a, Complex b) { return { a.re + b.re, a.im + b.im }; }
		Complex Sub(Complex a, Complex b) { return { a.re - b.re, a.im - b.im }; }
		Complex Scale(Complex a, float s) { return { a.re * s, a.im * s }; }
		Complex Conj(Complex a) { return { a.re, -a.im }; }

		/// Unnormalised inverse DFT x_j = sum X_m e^(2 pi i m j / N), N = MirrorSize, natural order in and out.
		class InverseFFT
		{
		public:
			InverseFFT()
			{
				for (uint32_t j = 0; j < MirrorSize / 2; ++j) {
					const double a = TwoPi * j / MirrorSize;
					twiddle[j] = { static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a)) };
				}
			}

			void Run(Complex* data, Complex* scratch) const
			{
				constexpr uint32_t half = MirrorSize / 2;
				Complex* a = data;
				Complex* b = scratch;
				for (uint32_t p = 1; p < MirrorSize; p <<= 1) {
					const uint32_t twiddleStride = half / p;  // exp(i pi k / p) = twiddle[k * N / (2p)]
					for (uint32_t t = 0; t < half; ++t) {
						const uint32_t k = t & (p - 1);
						const Complex u0 = a[t];
						const Complex u1 = Mul(a[t + half], twiddle[k * twiddleStride]);
						const uint32_t j = (t << 1) - k;
						b[j] = Add(u0, u1);
						b[j + p] = Sub(u0, u1);
					}
					std::swap(a, b);
				}
				if (a != data)
					std::copy(a, a + MirrorSize, data);
			}

		private:
			std::array<Complex, MirrorSize / 2> twiddle{};
		};

		const InverseFFT& GetInverseFFT()
		{
			static const InverseFFT fft;
			return fft;
		}

		/// 2D inverse transform in place; only rows |n| <= MirrorBandIndex can be non-zero in the spectrum.
		void InverseFFT2D(std::vector<Complex>& grid)
		{
			const auto& fft = GetInverseFFT();
			std::array<Complex, MirrorSize> line{};
			std::array<Complex, MirrorSize> scratch{};
			for (int32_t n = -MirrorBandIndex; n <= MirrorBandIndex; ++n) {
				Complex* row = &grid[static_cast<size_t>((n + MirrorSize) % MirrorSize) * MirrorSize];
				fft.Run(row, scratch.data());
			}
			for (uint32_t x = 0; x < MirrorSize; ++x) {
				for (uint32_t y = 0; y < MirrorSize; ++y)
					line[y] = grid[static_cast<size_t>(y) * MirrorSize + x];
				fft.Run(line.data(), scratch.data());
				for (uint32_t y = 0; y < MirrorSize; ++y)
					grid[static_cast<size_t>(y) * MirrorSize + x] = line[y];
			}
		}

		/// Catmull-Rom taps of a periodic grid along one axis.
		struct Taps
		{
			uint32_t index[4];
			float weight[4];
		};

		Taps CubicTaps(double texel)
		{
			const double base = std::floor(texel);
			const float t = static_cast<float>(texel - base);
			const int64_t i0 = static_cast<int64_t>(base);
			Taps taps;
			for (int i = 0; i < 4; ++i) {
				const int64_t idx = (i0 - 1 + i) % static_cast<int64_t>(MirrorSize);
				taps.index[i] = static_cast<uint32_t>(idx < 0 ? idx + MirrorSize : idx);
			}
			const float t2 = t * t;
			const float t3 = t2 * t;
			taps.weight[0] = 0.5f * (-t3 + 2.0f * t2 - t);
			taps.weight[1] = 0.5f * (3.0f * t3 - 5.0f * t2 + 2.0f);
			taps.weight[2] = 0.5f * (-3.0f * t3 + 4.0f * t2 + t);
			taps.weight[3] = 0.5f * (t3 - t2);
			return taps;
		}

		/// Accumulates one mirror grid sampled at absolute (x, y) units, scaled by the given weights.
		void SampleMirror(const MirrorFrame::Grid& grid, uint32_t cascade, double x, double y, float vertical, float horizontal, WaveSnapshot::Displacement& out)
		{
			const double texelsPerUnit = MirrorSize / (CascadeLength[cascade] * UnitsPerMetre);
			const Taps tx = CubicTaps(x * texelsPerUnit);
			const Taps ty = CubicTaps(y * texelsPerUnit);
			float dx = 0.0f, dy = 0.0f, dz = 0.0f, vx = 0.0f, vy = 0.0f, vz = 0.0f;
			for (int j = 0; j < 4; ++j) {
				const size_t row = static_cast<size_t>(ty.index[j]) * MirrorSize;
				for (int i = 0; i < 4; ++i) {
					const float w = ty.weight[j] * tx.weight[i];
					const size_t idx = row + tx.index[i];
					dx += grid.dx[idx] * w;
					dy += grid.dy[idx] * w;
					dz += grid.dz[idx] * w;
					vx += grid.vx[idx] * w;
					vy += grid.vy[idx] * w;
					vz += grid.vz[idx] * w;
				}
			}
			out.dx += dx * horizontal;
			out.dy += dy * horizontal;
			out.dz += dz * vertical;
			out.vx += vx * horizontal;
			out.vy += vy * horizontal;
			out.vz += vz * vertical;
		}

		/**
		 * Computes mirror frames ahead of time on one worker thread. Deliberately never destroyed: joining or
		 * destroying a worker during DLL unload, after the process has already killed it, can hang the game.
		 */
		class MirrorWorker
		{
		public:
			static MirrorWorker& Get()
			{
				static MirrorWorker* instance = new MirrorWorker();
				return *instance;
			}

			void Request(int64_t step, const std::shared_ptr<const OceanSpectrum>& spectrum)
			{
				std::scoped_lock lock(mutex);
				if (done.contains(step) || running.contains(step))
					return;
				for (const auto& job : queue) {
					if (job.step == step)
						return;
				}
				queue.push_back({ step, spectrum });
				signal.notify_all();
			}

			/// The frame for `step`; computes it on the calling thread when the worker has not started it.
			std::shared_ptr<const MirrorFrame> Acquire(int64_t step, const std::shared_ptr<const OceanSpectrum>& spectrum)
			{
				std::unique_lock lock(mutex);
				std::shared_ptr<const OceanSpectrum> source = spectrum;
				for (auto it = queue.begin(); it != queue.end(); ++it) {
					if (it->step == step) {
						source = it->spectrum;
						queue.erase(it);
						break;
					}
				}
				if (running.contains(step))
					signal.wait(lock, [&] { return done.contains(step); });
				if (const auto it = done.find(step); it != done.end())
					return it->second;

				lock.unlock();
				auto frame = SafeCompute(*source, step);
				lock.lock();
				done[step] = frame;
				return frame;
			}

			/// Forgets every frame outside [first, last].
			void Trim(int64_t first, int64_t last)
			{
				std::scoped_lock lock(mutex);
				std::erase_if(done, [&](const auto& entry) { return entry.first < first || entry.first > last; });
				std::erase_if(queue, [&](const Job& job) { return job.step < first || job.step > last; });
			}

		private:
			struct Job
			{
				int64_t step;
				std::shared_ptr<const OceanSpectrum> spectrum;
			};

			MirrorWorker()
			{
				std::thread([this] { Run(); }).detach();
			}

			static std::shared_ptr<const MirrorFrame> SafeCompute(const OceanSpectrum& spectrum, int64_t step)
			{
				try {
					return ComputeMirrorFrame(spectrum, static_cast<double>(step) * MirrorStep);
				} catch (...) {
					return nullptr;
				}
			}

			void Run()
			{
				std::unique_lock lock(mutex);
				for (;;) {
					signal.wait(lock, [&] { return !queue.empty(); });
					Job job = std::move(queue.front());
					queue.pop_front();
					running.insert(job.step);
					lock.unlock();
					auto frame = SafeCompute(*job.spectrum, job.step);
					lock.lock();
					running.erase(job.step);
					done[job.step] = std::move(frame);
					signal.notify_all();
				}
			}

			std::mutex mutex;
			std::condition_variable signal;
			std::deque<Job> queue;
			std::set<int64_t> running;
			std::map<int64_t, std::shared_ptr<const MirrorFrame>> done;
		};
	}

	// Spectrum

	void OceanNoise(int32_t m, int32_t n, uint32_t cascade, float& re, float& im)
	{
		const uint32_t key = (static_cast<uint32_t>(m + 32768) & 0xFFFFu) | ((static_cast<uint32_t>(n + 32768) & 0xFFFFu) << 16);
		const uint32_t h1 = HashU(key ^ (cascade * 0x68E31DA4u));
		const uint32_t h2 = HashU(h1 + 0x9E3779B9u);
		const float u1 = (static_cast<float>(h1 >> 8) + 0.5f) * (1.0f / 16777216.0f);
		const float u2 = static_cast<float>(h2 >> 8) * (1.0f / 16777216.0f);
		// Box-Muller; E|xi|^2 = 1.
		const float r = std::sqrt(-2.0f * std::log(u1)) / std::numbers::sqrt2_v<float>;
		const float a = static_cast<float>(TwoPi) * u2;
		re = r * std::cos(a);
		im = r * std::sin(a);
	}

	float DispersionSteps(float k)
	{
		return std::max(std::floor(std::sqrt(G * k) / Omega0 + 0.5f), 1.0f);
	}

	float OceanSpectrum::Amplitude(float kx, float ky, float dk, uint32_t cascade) const
	{
		const CascadeBand& band = cascades[cascade];
		const float k = std::sqrt(kx * kx + ky * ky);
		// Lattice points exactly on a band start (|index| = CascadeBandStart) must land on the same side on
		// the GPU and the CPU whatever the rounding: the margin is far below the gap to the next lattice radius.
		if (k <= 0.0f || k < band.kLow * BandMargin || k >= band.kHigh * BandMargin)
			return 0.0f;
		const float omega = std::sqrt(G * k);
		const float cosWind = (kx * windDirX + ky * windDirY) / k;
		float density = Jonswap(omega, peakOmega, JonswapAlpha, JonswapGamma) * heightScale * heightScale *
		                Spreading(cosWind, MitsuyasuExponent(omega, peakOmega, spreadPeak));
		if (swellAlpha > 0.0f) {
			const float cosSwell = (kx * swellDirX + ky * swellDirY) / k;
			density += Jonswap(omega, swellPeak, swellAlpha, swellGamma) * Spreading(cosSwell, swellSpread);
		}
		// E(kx, ky) = S(omega) D(theta) (d omega / dk) / k; each travelling wave holds half of its cell's variance.
		const float energy = density * G / (2.0f * omega * k);
		float amplitude = std::sqrt(std::max(energy, 0.0f) * dk * dk * 0.5f);
		if (band.kFadeStart > 0.0f)
			amplitude *= 1.0f - Smoothstep(band.kFadeStart, band.kHigh, k);
		return amplitude;
	}

	namespace
	{
		/**
		 * The integrals of a sea state: the swell's level, each band's statistics and the wind sea's variance. They depend
		 * on the wind speed, height scale, swell height, period and peakedness and the FFT size, not on the directions,
		 * so GenerateSpectrum caches them between frames.
		 */
		struct SpectrumIntegrals
		{
			bool valid = false;
			// What they were integrated for (sanitised as GenerateSpectrum uses them).
			float windSpeed = 0.0f;
			float heightScale = 0.0f;
			float swellHeight = 0.0f;
			float swellPeriod = 0.0f;
			float swellGamma = 0.0f;
			uint32_t resolution = 0;

			float swellAlpha = 0.0f;
			std::array<CascadeBand, NumCascades> cascades{};
			double totalVariance = 0.0;
			double totalSlope = 0.0;
			double windSeaVariance = 0.0;  ///< m0 of the wind sea at unit height scale (m^2)

			bool Matches(float U, const OceanSpectrum& s, const SpectrumParams& params) const
			{
				return valid && windSpeed == U && heightScale == s.heightScale && swellHeight == params.swellHeight && swellPeriod == params.swellPeriod &&
				       swellGamma == s.swellGamma && resolution == s.resolution;
			}
		};

		/// Integrates `s` (wind, height scale, swell peak and peakedness, bands' ranges set) into `out`.
		void IntegrateSpectrum(OceanSpectrum& s, const SpectrumParams& params, SpectrumIntegrals& out)
		{
			// Swell: a narrow JONSWAP from a distant storm, scaled to the requested significant height.
			s.swellAlpha = 0.0f;
			if (HasSwell(params)) {
				const double m0 = JonswapVariance(s.swellPeak, 1.0f, s.swellGamma, 0.3, 8.0);
				const double target = params.swellHeight * 0.25;
				s.swellAlpha = m0 > 0.0 ? static_cast<float>(target * target / m0) : 0.0f;
			}

			// Statistics per band (directions integrate to one).
			double totalVariance = 0.0, totalSlope = 0.0;
			for (uint32_t c = 0; c < NumCascades; ++c) {
				CascadeBand& band = s.cascades[c];
				const double dk = TwoPi / CascadeLength[c];
				const double lo = std::log(std::max<double>(band.kLow, 0.5 * dk));
				const double hi = std::log(band.kHigh);
				double variance = 0.0, slope = 0.0, omegaSum = 0.0, kSum = 0.0;
				constexpr int Samples = 256;
				double k0 = std::exp(lo);
				for (int i = 0; i < Samples; ++i) {
					const double k1 = std::exp(lo + (hi - lo) * (i + 1) / Samples);
					const float k = static_cast<float>(0.5 * (k0 + k1));
					double e = BandDensity(s, k) * (k1 - k0);
					if (band.kFadeStart > 0.0f) {
						const float fade = 1.0f - Smoothstep(band.kFadeStart, band.kHigh, k);
						e *= fade * fade;
					}
					variance += e;
					slope += e * k * k;
					omegaSum += e * std::sqrt(G * k);
					kSum += e * k;
					k0 = k1;
				}
				band.variance = static_cast<float>(variance);
				band.meanSquareSlope = static_cast<float>(slope);
				if (variance > 1e-12) {
					band.meanOmega = static_cast<float>(omegaSum / variance);
					band.meanK = static_cast<float>(kSum / variance);
				} else {
					band.meanK = std::sqrt(std::max(band.kLow, static_cast<float>(dk)) * band.kHigh);
					band.meanOmega = std::sqrt(G * band.meanK);
				}
				const float r = s.peakOmega / band.meanOmega;
				band.pmWeightOpenSea = std::exp(-1.25f * r * r * r * r);
				totalVariance += variance;
				totalSlope += slope;
			}

			// The wind sea on its own (Hs = 4 sqrt(m0)), over the whole spectrum rather than the cascades' bands: the shore
			// waves take their heights from it.
			const double m0 = JonswapVariance(s.peakOmega, JonswapAlpha, JonswapGamma, 0.3, 20.0);

			out.valid = true;
			out.windSpeed = s.windSpeed;
			out.heightScale = s.heightScale;
			out.swellHeight = params.swellHeight;
			out.swellPeriod = params.swellPeriod;
			out.swellGamma = s.swellGamma;
			out.resolution = s.resolution;
			out.swellAlpha = s.swellAlpha;
			out.cascades = s.cascades;
			out.totalVariance = totalVariance;
			out.totalSlope = totalSlope;
			out.windSeaVariance = m0;
		}
	}

	OceanSpectrum GenerateSpectrum(const SpectrumParams& params)
	{
		OceanSpectrum s;
		const float U = std::max(params.windSpeed, 0.5f);
		s.windSpeed = U;
		s.windDirX = std::cos(params.windDirection);
		s.windDirY = std::sin(params.windDirection);
		s.peakOmega = 0.877f * G / U;  // Pierson-Moskowitz fully developed peak
		s.heightScale = std::max(params.heightScale, 0.0f);
		const float narrow = 1.0f - std::clamp(params.spread, 0.0f, 1.0f);
		s.spreadPeak = 2.0f + 38.0f * narrow * narrow;
		s.resolution = std::clamp(params.resolution, 64u, 1024u);
		s.swellGamma = std::max(params.swellGamma, 1.0f);
		s.swellSpread = std::clamp(params.swellSpread, 1.0f, 120.0f);

		if (HasSwell(params)) {
			s.swellPeak = static_cast<float>(TwoPi) / params.swellPeriod;
			s.swellDirX = std::cos(params.swellDirection);
			s.swellDirY = std::sin(params.swellDirection);
		}

		// Bands: each cascade from CascadeBandStart of its own lattice steps to the start of the next one;
		// the smallest fades out before its Nyquist frequency.
		for (uint32_t c = 0; c < NumCascades; ++c) {
			CascadeBand& band = s.cascades[c];
			band.length = static_cast<float>(CascadeLength[c]);
			const float dk = static_cast<float>(TwoPi / CascadeLength[c]);
			band.kLow = c == 0 ? 0.0f : static_cast<float>(CascadeBandStart) * dk;
			if (c + 1 < NumCascades) {
				band.kHigh = static_cast<float>(CascadeBandStart * TwoPi / CascadeLength[c + 1]);
			} else {
				const float nyquist = static_cast<float>(Pi) * static_cast<float>(s.resolution) / band.length;
				band.kHigh = 0.85f * nyquist;
				band.kFadeStart = 0.6f * nyquist;
			}
		}

		// The integrals, again only when what they depend on has changed (the main thread is their only caller).
		thread_local SpectrumIntegrals integrals;
		if (integrals.Matches(U, s, params)) {
			s.swellAlpha = integrals.swellAlpha;
			s.cascades = integrals.cascades;
		} else {
			IntegrateSpectrum(s, params, integrals);
		}
		const double totalVariance = integrals.totalVariance;
		const double totalSlope = integrals.totalSlope;

		// Choppiness: keep the surface from folding over itself (Jacobian < 0) more than ~3 sigma out.
		// The divergence of the horizontal displacement has a standard deviation of lambda * sqrt(mss).
		const float slopeStd = static_cast<float>(std::sqrt(totalSlope));
		s.choppiness = std::max(params.choppiness, 0.0f) * std::min(1.0f, slopeStd > 1e-6f ? (1.0f / 3.0f) / slopeStd : 1.0f);

		const float sigma = static_cast<float>(std::sqrt(totalVariance));
		s.meanSquareSlope = static_cast<float>(totalSlope);
		s.significantHeight = 4.0f * sigma * static_cast<float>(UnitsPerMetre);
		// The wind sea and the swell on their own: the shore waves take their heights from these. The swell was normalised
		// to its height (IntegrateSpectrum).
		s.windSeaHeight = 4.0f * static_cast<float>(std::sqrt(std::max(integrals.windSeaVariance, 0.0))) * s.heightScale * static_cast<float>(UnitsPerMetre);
		s.swellHeight = s.swellAlpha > 0.0f ? params.swellHeight * static_cast<float>(UnitsPerMetre) : 0.0f;
		s.displacementBound = 5.0f * sigma * std::max(1.0f, s.choppiness) * static_cast<float>(UnitsPerMetre) + 1.0f;
		s.calm = 4.0f * sigma < 0.01f;
		return s;
	}

	float ShoreHandOver(float omega, float trainOmega)
	{
		return 1.0f - Smoothstep(1.0f, 2.0f, std::log2(omega / std::max(trainOmega, 1e-3f)));
	}

	float ShoreSurfShare(float deepHeightMetres, float depthMetres, float trainOmega)
	{
		const float depth = std::max(depthMetres, 0.05f);
		const float shoaled = ShoreHeightRatio * deepHeightMetres * ShoalingCoefficient(std::max(trainOmega, 1e-3f), depth);
		return Smoothstep(0.3f, 0.8f, shoaled / (ShoreBreakerLimit * depth));
	}

	ShoreParams UpdateShoreParams(const OceanSpectrum& spectrum, const ShoreParams* previous, double dt, const ShoreTuning& tuning)
	{
		ShoreParams p;
		p.trainCycles = tuning.trainCycles;
		p.setVariation = tuning.setVariation;
		p.crestLength = tuning.crestLength;
		p.crestWobble = tuning.crestWobble;
		// The shore train carries the open sea's swell and wind sea.
		p.swellHeight = spectrum.swellHeight;
		p.windSeaHeight = spectrum.windSeaHeight;

		// The dominant sea: the swell where it is higher than the open-sea wind sea, else the wind sea.
		const bool swell = spectrum.swellHeight > spectrum.windSeaHeight;
		const float peak = swell ? spectrum.swellPeak : spectrum.peakOmega;
		// Skyrim's coast is compressed as its distances are (FetchScale): a bay a few hundred metres across holds the coast of
		// a real one kilometres across. Waves of the open sea's period would be as long as the beach is deep, one crest at a
		// time, and their surf similarity would make most shores surge; its shores get the periods that fit a train of them.
		const float targetOmega = std::clamp(peak, static_cast<float>(TwoPi / ShoreLongestPeriod), static_cast<float>(TwoPi / ShoreShortestPeriod));
		const float targetSwellDirection = std::atan2(spectrum.swellDirY, spectrum.swellDirX);

		if (previous && previous->omega > 0.0f) {
			// Eased over 8 s (as the wind), in log space so up and down take as long, so a change of dominant sea never
			// closes up or spreads every crest at once.
			const float ease = 1.0f - static_cast<float>(std::exp(-std::max(dt, 0.0) / 8.0));
			p.omega = previous->omega * std::exp((std::log(targetOmega) - std::log(previous->omega)) * ease);
			p.seaOmega = previous->seaOmega * std::exp((std::log(std::max(peak, 1e-3f)) - std::log(std::max(previous->seaOmega, 1e-3f))) * ease);
			p.swellDirection = previous->swellDirection + static_cast<float>(std::remainder(static_cast<double>(targetSwellDirection) - previous->swellDirection, TwoPi)) * ease;
		} else {
			p.omega = targetOmega;
			p.seaOmega = std::max(peak, 1e-3f);
			p.swellDirection = targetSwellDirection;
		}
		// The clock integrates the frequency, so a frequency that changes never moves the waves.
		p.rate = p.omega;
		p.phase = previous ? std::fmod(previous->phase + static_cast<double>(p.rate) * dt, TwoPi * ShoreClockCycles) : 0.0;

		const float units = static_cast<float>(UnitsPerMetre);
		p.period = static_cast<float>(TwoPi) / p.omega;
		const float L0 = G * p.period * p.period / static_cast<float>(TwoPi);  // m
		p.deepLength = L0 * units;
		// The run-up is the real sea's: its waves keep their own period, not the shore train's short one (Stockdon's
		// run-up grows with sqrt(H0 L0)).
		const float seaPeriod = static_cast<float>(TwoPi) / std::max(p.seaOmega, 1e-3f);
		const float seaL0 = G * seaPeriod * seaPeriod / static_cast<float>(TwoPi);  // m
		p.seaLength = seaL0 * units;

		// Run-up bound for the mesh and the swash simulation's sheet (Shore0.w): Stockdon et al. (2006), 2 % exceedance,
		// R = 1.1 (<eta> + S / 2) with set-up <eta> = 0.35 b sqrt(H0 L0) and swash S = sqrt(H0 L0 (0.563 b^2 + 0.004)),
		// for the biggest set's highest wave (ShoreSetCeiling) on a steep (b = 0.2) beach, with a margin.
		constexpr float Slope = 0.2f;
		const float highest = ShoreSetCeiling * p.MaxDeepHeight() / units;
		const float hl = std::sqrt(highest * seaL0);
		const float runup = 1.1f * (0.35f * Slope * hl + 0.5f * hl * std::sqrt(0.563f * Slope * Slope + 0.004f));
		p.maxRunup = runup * units + 20.0f;
		return p;
	}

	// CPU mirror

	namespace
	{
		/// The time-independent part of a mirror frame: the wave coefficients of every component in the mirrored bands.
		struct MirrorLattice
		{
			struct Point
			{
				uint32_t index;    ///< row-major position in the mirror grid
				float dirX, dirY;  ///< unit wavenumber direction
				float steps;       ///< quantised frequency, multiples of 2 pi / LoopPeriod
				Complex h0;        ///< wave travelling along +k
				Complex h0mConj;   ///< conj of the wave travelling along -k
			};
			std::array<std::vector<Point>, MirroredCascades> points;
			OceanSpectrum source;
		};

		bool Close(float a, float b, float tolerance)
		{
			return std::abs(a - b) <= tolerance * std::max(std::abs(a), std::abs(b)) + 1e-7f;
		}

		/// The sea state changes slowly (the wind is smoothed over seconds), so most frames reuse the coefficients.
		bool SameShape(const OceanSpectrum& a, const OceanSpectrum& b)
		{
			constexpr float t = 1e-3f;
			return Close(a.peakOmega, b.peakOmega, t) && Close(a.heightScale, b.heightScale, t) && Close(a.spreadPeak, b.spreadPeak, t) &&
			       Close(a.swellAlpha, b.swellAlpha, t) && Close(a.swellPeak, b.swellPeak, t) && Close(a.swellGamma, b.swellGamma, t) && Close(a.swellSpread, b.swellSpread, t) && std::abs(a.windDirX - b.windDirX) < t &&
			       std::abs(a.windDirY - b.windDirY) < t && std::abs(a.swellDirX - b.swellDirX) < t && std::abs(a.swellDirY - b.swellDirY) < t;
		}

		std::unique_ptr<MirrorLattice> BuildLattice(const OceanSpectrum& spectrum)
		{
			auto lattice = std::make_unique<MirrorLattice>();
			lattice->source = spectrum;
			for (uint32_t c = 0; c < MirroredCascades; ++c) {
				auto& points = lattice->points[c];
				const float dk = static_cast<float>(TwoPi / CascadeLength[c]);
				for (int32_t n = -MirrorBandIndex; n <= MirrorBandIndex; ++n) {
					for (int32_t m = -MirrorBandIndex; m <= MirrorBandIndex; ++m) {
						if (m == 0 && n == 0)
							continue;
						const float kx = static_cast<float>(m) * dk;
						const float ky = static_cast<float>(n) * dk;
						const float a = spectrum.Amplitude(kx, ky, dk, c);
						const float am = spectrum.Amplitude(-kx, -ky, dk, c);
						if (a <= 0.0f && am <= 0.0f)
							continue;
						const float k = std::sqrt(kx * kx + ky * ky);
						Complex xi, xim;
						OceanNoise(m, n, c, xi.re, xi.im);
						OceanNoise(-m, -n, c, xim.re, xim.im);
						MirrorLattice::Point point;
						point.index = static_cast<uint32_t>((n + static_cast<int32_t>(MirrorSize)) % MirrorSize) * MirrorSize + static_cast<uint32_t>((m + static_cast<int32_t>(MirrorSize)) % MirrorSize);
						point.dirX = kx / k;
						point.dirY = ky / k;
						point.steps = DispersionSteps(k);
						point.h0 = Scale(xi, a);
						point.h0mConj = Conj(Scale(xim, am));
						points.push_back(point);
					}
				}
			}
			return lattice;
		}
	}

	std::shared_ptr<const MirrorFrame> ComputeMirrorFrame(const OceanSpectrum& spectrum, double time)
	{
		thread_local std::unique_ptr<MirrorLattice> lattice;
		if (!lattice || !SameShape(lattice->source, spectrum))
			lattice = BuildLattice(spectrum);

		auto frame = std::make_shared<MirrorFrame>();
		frame->time = time;
		double tau = std::fmod(time, LoopPeriod) / LoopPeriod;
		if (tau < 0.0)
			tau += 1.0;
		const float lambda = spectrum.choppiness;
		const float units = static_cast<float>(UnitsPerMetre);
		constexpr size_t Count = static_cast<size_t>(MirrorSize) * MirrorSize;

		std::vector<Complex> p0(Count), p1(Count), p2(Count);
		for (uint32_t c = 0; c < MirroredCascades; ++c) {
			std::fill(p0.begin(), p0.end(), Complex{ 0.0f, 0.0f });
			std::fill(p1.begin(), p1.end(), Complex{ 0.0f, 0.0f });
			std::fill(p2.begin(), p2.end(), Complex{ 0.0f, 0.0f });

			for (const auto& point : lattice->points[c]) {
				const double cycles = point.steps * tau;
				const double phase = TwoPi * (cycles - std::floor(cycles));
				const float cp = static_cast<float>(std::cos(phase));
				const float sp = static_cast<float>(std::sin(phase));
				const float omega = point.steps * Omega0;

				// Travelling along +k: h0 e^(-i w t); along -k: conj(h0(-k)) e^(+i w t).
				const Complex forward = Mul(point.h0, { cp, -sp });
				const Complex backward = Mul(point.h0mConj, { cp, sp });
				const Complex H = Add(forward, backward);
				const Complex Gv = Sub(forward, backward);  // dH/dt = -i omega Gv

				// Dx + i Dy = lambda H (i kx - ky) / k
				p0[point.index] = Scale(Mul(H, { -point.dirY, point.dirX }), lambda);
				// Dz + i Vz with Vz = -i omega Gv
				p1[point.index] = Add(H, Scale(Gv, omega));
				// Vx + i Vy = lambda omega Gv (kx + i ky) / k
				p2[point.index] = Scale(Mul(Gv, { point.dirX, point.dirY }), lambda * omega);
			}

			InverseFFT2D(p0);
			InverseFFT2D(p1);
			InverseFFT2D(p2);

			auto& grid = frame->grids[c];
			grid.dx.resize(Count);
			grid.dy.resize(Count);
			grid.dz.resize(Count);
			grid.vx.resize(Count);
			grid.vy.resize(Count);
			grid.vz.resize(Count);
			for (size_t i = 0; i < Count; ++i) {
				grid.dx[i] = p0[i].re * units;
				grid.dy[i] = p0[i].im * units;
				grid.dz[i] = p1[i].re * units;
				grid.vz[i] = p1[i].im * units;
				grid.vx[i] = p2[i].re * units;
				grid.vy[i] = p2[i].im * units;
			}
		}
		return frame;
	}

	void OceanMirror::Update(const std::shared_ptr<const OceanSpectrum>& spectrum, double time)
	{
		if (!spectrum || spectrum->calm) {
			frame0.reset();
			frame1.reset();
			alpha = 0.0f;
			return;
		}
		auto& worker = MirrorWorker::Get();
		const int64_t step = static_cast<int64_t>(std::floor(time / MirrorStep));
		worker.Trim(step, step + 2);
		// The frame after next is computed ahead, so the worker is always one step in front.
		worker.Request(step + 1, spectrum);
		worker.Request(step + 2, spectrum);
		frame0 = worker.Acquire(step, spectrum);
		frame1 = worker.Acquire(step + 1, spectrum);
		alpha = static_cast<float>(std::clamp((time - static_cast<double>(step) * MirrorStep) / MirrorStep, 0.0, 1.0));
		if (!frame0 || !frame1) {
			frame0.reset();
			frame1.reset();
		}
	}

	void OceanMirror::Reset()
	{
		frame0.reset();
		frame1.reset();
		alpha = 0.0f;
	}

	// Environment

	float FetchPeakOmega(float fetchMetres, float windSpeed, float openSeaPeak)
	{
		const float U = std::max(windSpeed, 0.5f);
		const float F = std::max(fetchMetres, 10.0f);
		const float omega = 22.0f * std::pow(G * G / (U * F), 1.0f / 3.0f);
		return std::max(omega, openSeaPeak);
	}

	float FetchHeightRatio(float fetchMetres, float windSpeed)
	{
		// Hs(F) = 0.0016 sqrt(g F) U / g  versus  Hs(inf) = 0.21 U^2 / g
		const float U = std::max(windSpeed, 0.5f);
		return std::clamp(0.0016f / 0.21f * std::sqrt(G * std::max(fetchMetres, 0.0f)) / U, 0.0f, 1.0f);
	}

	float FetchEnergyGain(float fetchMetres, float windSpeed)
	{
		// JONSWAP alpha = 0.076 (gF/U^2)^-0.22 (fitted with gamma 3.3) against the open sea's JonswapAlpha; the cap keeps 4x PM's 0.0081.
		const float U = std::max(windSpeed, 0.5f);
		const float chi = G * std::max(fetchMetres, 10.0f) / (U * U);
		const float alpha = 0.076f * std::pow(chi, -0.22f);
		return std::sqrt(std::clamp(alpha / JonswapAlpha, 1.0f, 4.0f * 0.0081f / JonswapAlpha));
	}

	bool Bathymetry::Contains(float x, float y) const
	{
		if (!Valid())
			return false;
		const float fx = (x - minX) / stepX;
		const float fy = (y - minY) / stepY;
		return fx >= 0.0f && fy >= 0.0f && fx <= static_cast<float>(width - 1) && fy <= static_cast<float>(height - 1);
	}

	float Bathymetry::Sample(float x, float y) const
	{
		const float fx = std::clamp((x - minX) / stepX, 0.0f, static_cast<float>(width - 1));
		const float fy = std::clamp((y - minY) / stepY, 0.0f, static_cast<float>(height - 1));
		const uint32_t x0 = std::min(static_cast<uint32_t>(fx), width - 2);
		const uint32_t y0 = std::min(static_cast<uint32_t>(fy), height - 2);
		const float tx = fx - x0;
		const float ty = fy - y0;
		const float* row0 = &heights[y0 * width];
		const float* row1 = row0 + width;
		const float a = row0[x0] + (row0[x0 + 1] - row0[x0]) * tx;
		const float b = row1[x0] + (row1[x0 + 1] - row1[x0]) * tx;
		return a + (b - a) * ty;
	}

	float FetchField::SampleMetres(float x, float y, float windDirection) const
	{
		if (!Valid())
			return openSeaKm * 1000.0f;

		constexpr float cellSize = static_cast<float>(CellSize);
		const float cx = x / cellSize - minCellX - 0.5f;
		const float cy = y / cellSize - minCellY - 0.5f;
		if (cx < -0.5f || cy < -0.5f || cx > width - 0.5f || cy > height - 0.5f)
			return openSeaKm * 1000.0f;

		float slice = static_cast<float>(Wrap(windDirection) / TwoPi) * Directions;
		const uint32_t s0 = static_cast<uint32_t>(slice) % Directions;
		const uint32_t s1 = (s0 + 1) % Directions;
		const float ts = slice - std::floor(slice);

		auto fetchAt = [&](uint32_t s) {
			const float fx = std::clamp(cx, 0.0f, static_cast<float>(width - 1));
			const float fy = std::clamp(cy, 0.0f, static_cast<float>(height - 1));
			const uint32_t x0 = std::min(static_cast<uint32_t>(fx), width > 1 ? width - 2 : 0);
			const uint32_t y0 = std::min(static_cast<uint32_t>(fy), height > 1 ? height - 2 : 0);
			const uint32_t x1 = std::min(x0 + 1, width - 1);
			const uint32_t y1 = std::min(y0 + 1, height - 1);
			const float tx = fx - x0;
			const float ty = fy - y0;
			const float* base = &kilometres[static_cast<size_t>(s) * width * height];
			const float a = base[y0 * width + x0] + (base[y0 * width + x1] - base[y0 * width + x0]) * tx;
			const float b = base[y1 * width + x0] + (base[y1 * width + x1] - base[y1 * width + x0]) * tx;
			return a + (b - a) * ty;
		};

		return (fetchAt(s0) + (fetchAt(s1) - fetchAt(s0)) * ts) * 1000.0f;
	}

	// Snapshot queries

	namespace
	{
		/// How far train `j`'s crests run ahead of a straight front along the coast (waves). Mirrors PBRWater::ShoreWobble.
		float ShoreWobble(const ShoreParams& p, float coastX, float coastY, float clock, uint32_t j)
		{
			const float scale = std::max(2.0f * p.deepLength, 1.0f);
			const float qx = coastX / scale, qy = coastY / scale;
			const float seed = 2.39996f * static_cast<float>(j);
			auto along = [&](float angle) { return qx * std::cos(angle) + qy * std::sin(angle); };
			const float w = 0.5f * std::sin(along(seed) + clock * (37.0f / 1024.0f) + seed) +
			                0.3f * std::sin(1.73f * along(seed + 2.1f) - clock * (61.0f / 1024.0f) + 1.3f * seed) +
			                0.2f * std::sin(2.91f * along(seed + 4.3f) + clock * (89.0f / 1024.0f) + 2.7f * seed);
			return p.crestWobble * w;
		}

		/// Weggel's (1972) breaker index on a slope `slope` for a breaker of `heightMetres` and `period` (s). Mirrors PBRWater::ShoreBreakerIndex.
		float ShoreBreakerIndex(float slope, float heightMetres, float period)
		{
			const float m = std::clamp(slope, 0.0f, 0.1f);
			const float a = 43.75f * (1.0f - std::exp(-19.0f * m));
			const float b = 1.56f / (1.0f + std::exp(-19.5f * m));
			return std::clamp(b - a * heightMetres / (static_cast<float>(G) * period * period), 0.6f, 1.2f);
		}

		/// A wave's stage from its shoaled height over its breaker limit (half its cube up to the limit): past it, by the distance it has travelled
		/// since breaking (Galvin's plunge distance, shorter for spillers, then a half-length transition into the bore).
		/// Mirrors PBRWater::ShoreBreakerStage.
		float ShoreBreakerStage(float ratio, float slope, float index, float plunging)
		{
			if (ratio <= 1.0f)
				return 0.5f * ratio * ratio * ratio;
			const float m = std::clamp(slope, 0.01f, 0.3f);
			const float depthShare = std::pow(ratio, -0.8f);
			const float travelled = (1.0f - depthShare) / (index * m);
			const float plunge = std::max(4.0f - 9.25f * m, 2.0f) * (0.35f + 0.65f * plunging);
			const float transition = 0.5f * plunge;
			const float formed = 1.0f - (plunge + transition) * index * m;
			if (travelled < plunge)
				return 0.5f + 0.16f * travelled / plunge;
			if (travelled < plunge + transition)
				return 0.66f + 0.14f * (travelled - plunge) / transition;
			return 0.80f + 0.20f * std::clamp(1.0f - depthShare / std::max(formed, 1e-3f), 0.0f, 1.0f);
		}

		/// How much of a plunger a breaker is on a beach of surf similarity `iribarren`. Mirrors PBRWater::ShoreBreakerPlunging.
		float ShoreBreakerPlunging(float iribarren)
		{
			return Smoothstep(0.35f, 0.6f, iribarren) * (1.0f - Smoothstep(2.0f, 3.3f, iribarren));
		}

		/// A broken wave's height (m) as a bore: saturated in the inner surf (H/h 0.4 to 0.6 with the slope), never below a
		/// share of the breaker's height at the waterline. Mirrors PBRWater::ShoreBoreHeight.
		float ShoreBoreHeight(float height, float stage, float ratio, float slope, float index, float depth)
		{
			if (ratio <= 1.0f)
				return height;
			const float m = std::clamp(slope, 0.01f, 0.3f);
			const float breakerHeight = index * depth * std::pow(ratio, 0.8f);
			const float saturated = (0.4f + 0.2f * std::clamp((m - 0.02f) / 0.08f, 0.0f, 1.0f)) * depth;
			const float front = std::max(saturated, 0.15f * breakerHeight * Smoothstep(0.05f, 0.4f, depth)) / 0.58f;
			return height + (front - height) * Smoothstep(0.66f, 0.80f, stage);
		}

		/// The signed share of the wind that reaches the waves, -1..1 (positive onshore): its strength times its component
		/// along the waves' travel. Mirrors PBRWater::ShoreOnshoreWind.
		float ShoreOnshoreWind(const ShoreTrainContext& t, float dirX, float dirY)
		{
			return t.windStrength * (t.windX * dirX + t.windY * dirY);
		}

		/// The surf similarity the breakers take their type from, moved by the wind. Mirrors PBRWater::ShoreBreakerIribarren.
		float ShoreBreakerIribarren(const ShoreTrainContext& t, float dirX, float dirY)
		{
			return t.iribarren * (1.0f - ShoreWindPlunge * ShoreOnshoreWind(t, dirX, dirY));
		}

		/**
		 * Displacement (units) and velocity (units/s) of the shore wave trains at (x, y), times the hand-over weight.
		 * Mirrors PBRWater::ShoreWaveAt, AddShoreWaves and ShoreWaves in PBRWater.hlsli at full resolution (scale 0): each
		 * wave's height and stage from the depth under its own crest, its shape from the profile table (uncurled: the curl
		 * is the shaders' alone). The velocity is the displacement's rate of change as the wave passes.
		 */
		WaveSnapshot::Displacement ShoreTrain(const ShoreParams& p, const ShoreField& field, const ShoreTrainContext& t, const ShoreField::Sample& ray, float x, float y)
		{
			const float tracedOmega = field.omega;
			WaveSnapshot::Displacement out;
			const float slowness = std::sqrt(ray.slownessX * ray.slownessX + ray.slownessY * ray.slownessY);
			if (slowness <= 1e-9f || t.deepHeight <= 0.0f)
				return out;
			// Shorter than a unit where fronts meet, as PBRWater::SampleShore.
			const float dirX = -ray.slownessX / std::max(slowness, std::max(tracedOmega, 1e-3f) / G);
			const float dirY = -ray.slownessY / std::max(slowness, std::max(tracedOmega, 1e-3f) / G);
			const float coastX = x + dirX * ray.distance;
			const float coastY = y + dirY * ray.distance;
			const float units = static_cast<float>(UnitsPerMetre);
			const double mainCycles = (p.phase + static_cast<double>(ray.phaseLag)) / TwoPi;

			// The sea's dominant waves: one train.
			{
				const float omega = std::max(tracedOmega, 1e-3f);
				const double cycles = mainCycles + static_cast<double>(ShoreWobble(p, coastX, coastY, static_cast<float>(p.phase), 0));
				const double index = std::floor(cycles);
				const float phase = static_cast<float>(cycles - index);
				const float wavelength = static_cast<float>(TwoPi) / (omega * std::max(slowness, omega / G));  // m, no longer than in deep water (as ShoreWaveAt)

				// The depth the wave answers to, read where its breaking crest stands (ShoreField::crestDepth).
				const float crestX = x + dirX * (phase - ShoreCrestReference) * wavelength * units;
				const float crestY = y + dirY * (phase - ShoreCrestReference) * wavelength * units;
				const float crestDepth = std::max(field.CrestDepthAt(crestX, crestY, t.depth), 0.05f);
				const float deep = ShoreHeightRatio * t.deepHeight;
				const float shoaled = deep * ShoreSet(p, coastX, coastY, static_cast<float>(index)) * ShoalingCoefficient(omega, crestDepth);
				// An onshore wind makes the wave break earlier, an offshore wind later (ShoreWindBreaking).
				const float breakerIndex = ShoreBreakerIndex(ray.slope, std::min(shoaled, ShoreBreakerLimit * crestDepth), static_cast<float>(TwoPi) / omega) * (1.0f - ShoreWindBreaking * ShoreOnshoreWind(t, dirX, dirY));
				const float limit = breakerIndex * crestDepth;
				const float stage = std::min(ShoreBreakerStage(shoaled / limit, ray.slope, breakerIndex, ShoreBreakerPlunging(ShoreBreakerIribarren(t, dirX, dirY))), 0.42f + 0.58f * t.beach);
				const float height = ShoreBoreHeight(std::min(std::min(shoaled, limit), ShoreSteepestWave * wavelength), stage, shoaled / limit, ray.slope, breakerIndex, crestDepth);
				const auto shape = GetShoreProfile().At(phase, stage);

				// Held so the surface never folds over itself (FoldLimit of the distance along the travel), by the stage's
				// steepest stretch: one reach for the whole wave; held lower as the bore forms, so its front keeps the
				// profile's ~30 degree ramp. Mirrors ShoreWaves.hlsli ShoreWaveShape.
				const float foldLimit = 0.6f + (0.1f - 0.6f) * Smoothstep(0.58f, 0.80f, stage);
				float forward = std::min(wavelength, ShoreForwardHeights * height);
				forward *= std::min(1.0f, foldLimit / std::max(shape.stretch * forward / std::max(wavelength, 1e-3f), 1e-4f));
				// Across the travel: held under half the inverse of the direction's turn (ShoreField::turn, per unit).
				const float turnLean = 2.0f * forward * ray.turn * static_cast<float>(UnitsPerMetre);
				forward /= std::sqrt(1.0f + turnLean * turnLean);
				const float localDepth = std::max(t.depth, 0.05f);
				const float localShoaled = deep * ShoalingCoefficient(omega, localDepth);
				const float localLimit = ShoreBreakerLimit * localDepth;
				const float meanLevel = std::min(localShoaled, localLimit) * (0.5f - 0.28f * std::clamp(2.0f * localShoaled / (localShoaled + localLimit), 0.0f, 1.0f));

				// A wave passes a fixed point in one period.
				const float rate = std::max(p.rate, 1e-3f) / static_cast<float>(TwoPi);
				const float scale = units * t.weight;
				out.dx += dirX * shape.forward * forward * scale;
				out.dy += dirY * shape.forward * forward * scale;
				out.dz += (shape.up * height - meanLevel) * scale;
				out.vx += dirX * shape.dForward * forward * rate * scale;
				out.vy += dirY * shape.dForward * forward * rate * scale;
				out.vz += shape.dUp * height * rate * scale;
			}
			return out;
		}
	}

	ShoreField::Sample WaveSnapshot::ShoreAt(float x, float y) const
	{
		ShoreField::Sample sample = shoreField ? shoreField->At(x, y) : ShoreField::Sample{};
		// As PBRWater::SampleShore: a new map takes over from its predecessor's travel times, each field's lag at the
		// frequency it was traced for, the predecessor's moved by the whole waves that make both agree at the player.
		if (shoreField && shorePrevious && shoreBlend < 1.0f) {
			const auto previous = shorePrevious->At(x, y);
			if (previous.weight > 0.0f) {
				// The predecessor's share runs out over its own border fade (its weight), as PBRWater::SampleShore.
				const float keep = (1.0f - shoreBlend) * previous.weight;
				sample.travelTime = Mix(sample.travelTime, previous.travelTime, keep);
				sample.phaseLag = Mix(sample.phaseLag, previous.phaseLag + shorePhaseOffset, keep);
				sample.distance = Mix(sample.distance, previous.distance, keep);
				sample.age = Mix(sample.age, previous.age, keep);
				sample.weight = Mix(sample.weight, previous.weight, keep);
			}
		}
		return sample;
	}

	float WaveSnapshot::VerticalBound() const
	{
		const float waves = ocean && !ocean->calm ? ocean->displacementBound : 0.0f;
		// The shore train stays within the open sea's height (shoaled, but held to the depth); the swash adds its run-up.
		return 2.0f * waves + (shore.enabled ? shore.MaxDeepHeight() + shore.maxRunup : 0.0f);
	}

	WaveSnapshot::Context WaveSnapshot::BuildContext(double x, double y, float waterZ) const
	{
		Context ctx{};
		const float windSpeed = ocean ? ocean->windSpeed : 0.5f;
		const float openPeak = ocean ? ocean->peakOmega : 1.0f;
		const float fetchMetres = fetch ? fetch->SampleMetres(static_cast<float>(x), static_cast<float>(y), windDirection) * fetchScale : (exterior ? 500000.0f : 50.0f);
		const float peakOmega = FetchPeakOmega(fetchMetres, windSpeed, openPeak);
		const float energyGain = FetchEnergyGain(fetchMetres, windSpeed);
		ctx.fetchRatio = FetchHeightRatio(fetchMetres, windSpeed);
		ctx.horizontalScale = 1.0f / energyGain;
		ctx.depth = 1e6f;
		ctx.hasTerrain = false;

		const float fx = static_cast<float>(x);
		const float fy = static_cast<float>(y);
		if (bathymetry && bathymetry->Contains(fx, fy)) {
			ctx.depth = std::max(waterZ - bathymetry->Sample(fx, fy), 0.0f);
			ctx.hasTerrain = true;
		}

		// Same weighting as PBRWater::BuildWaveContext in the shader (minus the render-only distance fade): the fetch-
		// limited spectrum, shoaling (Green's law) and depth-limited breaking.
		const float depthMetres = ctx.depth * static_cast<float>(MetresPerUnit);
		float variance = 0.0f;
		float deepVariance = 0.0f;
		for (uint32_t c = 0; c < NumCascades; ++c) {
			if (!ocean) {
				ctx.weight[c] = 0.0f;
				continue;
			}
			const CascadeBand& band = ocean->cascades[c];
			const float r = peakOmega / band.meanOmega;
			const float r2 = r * r;
			float weight = std::clamp(std::exp(-1.25f * r2 * r2) / std::max(band.pmWeightOpenSea, 1e-4f), 0.0f, 1.0f) * energyGain;
			deepVariance += weight * weight * band.variance;
			// Waves only feel a bottom shallower than about half their wavelength (k h < pi), as in the shader.
			if (ctx.hasTerrain && band.meanK * depthMetres < static_cast<float>(Pi))
				weight *= ShoalingCoefficient(band.meanOmega, depthMetres);
			ctx.weight[c] = weight;
			variance += weight * weight * band.variance;
		}
		if (ctx.hasTerrain) {
			const float significant = 4.0f * std::sqrt(variance) * static_cast<float>(UnitsPerMetre);
			const float breaking = std::min(1.0f, SurfHeightRatio * ctx.depth / std::max(significant, 1e-3f));
			for (auto& weight : ctx.weight)
				weight *= breaking;
		}

		// The shore wave train (PBRWater::BuildWaveContext and ShoreWaves): born in the open sea (ShoreField), it grows in
		// over its first wave and rides on the FFT sea; in the surf (ShoreSurfShare) the cascades carrying the same waves fade out as its
		// breakers come in, so the energy stays about the same and the short chop stays on top.
		if (shore.enabled && shoreField && ctx.hasTerrain && ocean) {
			const auto ray = ShoreAt(fx, fy);
			const float ageCycles = ray.age * shoreField->omega / static_cast<float>(TwoPi);
			// The direction as PBRWater::SampleShore: shorter than a unit where fronts meet, where the train fades out.
			const float slowness = std::sqrt(ray.slownessX * ray.slownessX + ray.slownessY * ray.slownessY);
			const float deepSlowness = std::max(shoreField->omega, 1e-3f) / G;
			const float dirX = slowness > 1e-9f ? -ray.slownessX / std::max(slowness, deepSlowness) : std::cos(windDirection);
			const float dirY = slowness > 1e-9f ? -ray.slownessY / std::max(slowness, deepSlowness) : std::sin(windDirection);
			const float coherence = std::sqrt(dirX * dirX + dirY * dirY);
			const float weight = Smoothstep(0.0f, 1.0f, ageCycles) * ray.weight * ray.room * Smoothstep(0.05f, 0.3f, coherence);
			if (weight > 0.0f) {
				ShoreTrainContext& t = ctx.train;
				t.weight = weight;
				t.depth = depthMetres;
				// The swell where this water is open to it, the wind sea as far as the fetch here (upwind open water) lets it
				// grow (as PBRWater::BuildWaveContext).
				// Each only onto the shores it travels towards, and no more than the open water behind lets through (as
				// PBRWater::BuildWaveContext).
				const float swell = shore.swellHeight * ray.exposure * Smoothstep(-0.3f, 0.5f, std::cos(shore.swellDirection) * dirX + std::sin(shore.swellDirection) * dirY);
				const float wind = shore.windSeaHeight * ctx.fetchRatio * Smoothstep(-0.3f, 0.5f, std::cos(windDirection) * dirX + std::sin(windDirection) * dirY);
				t.deepHeight = std::sqrt(swell * swell + wind * wind) * ray.shelter * static_cast<float>(MetresPerUnit);
				t.waterZ = waterZ;
				// Breaking or surging: the Iribarren number tan(beta) / sqrt(H0 / L0) of the waves that break here (Battjes
				// 1974), the shore train's own height and period where it is the bigger sea, the local sea's where no train
				// arrives, blended in between (as ctx.beach in the shader).
				const float deepHeight = 4.0f * std::sqrt(deepVariance) * static_cast<float>(UnitsPerMetre);
				const float localHeight = deepHeight * static_cast<float>(MetresPerUnit);
				float steepness = localHeight / (static_cast<float>(TwoPi) * G / std::max(peakOmega * peakOmega, 1e-4f));
				if (const float omega = shoreField->omega; omega > 1e-3f) {
					const float trainHeight = ShoreHeightRatio * t.deepHeight;
					const float trainSteepness = trainHeight / (static_cast<float>(TwoPi) * G / (omega * omega));
					steepness += (trainSteepness - steepness) * std::clamp(trainHeight / std::max(localHeight, 1e-3f), 0.0f, 1.0f);
				}
				const float iribarren = ray.slope / std::sqrt(std::max(steepness, 1e-4f));
				t.iribarren = iribarren;
				// The wind that makes the waves spill and break early (onshore) or plunge and break late (offshore), as
				// PBRWater::ShoreOnshoreWind reads it (Params0.y, Params1.xy).
				t.windX = std::cos(windDirection);
				t.windY = std::sin(windDirection);
				t.windStrength = Smoothstep(2.0f, 12.0f, windSpeed);
				t.beach = Smoothstep(3.3f, 2.0f, iribarren) * ray.weight * ray.room * std::clamp(deepHeight - 1.0f, 0.0f, 1.0f);
				const float handOver = weight * ShoreSurfShare(t.deepHeight, depthMetres, shoreField->omega);
				for (uint32_t c = 0; c < NumCascades; ++c) {
					ctx.weight[c] *= 1.0f - handOver * ShoreHandOver(ocean->cascades[c].meanOmega, shoreField->omega);
				}
			}
		}
		return ctx;
	}

	WaveSnapshot::Displacement WaveSnapshot::Evaluate(double x, double y, const Context& ctx) const
	{
		Displacement out;
		if (mirror0 && mirror1) {
			Displacement a, b;
			for (uint32_t c = 0; c < MirroredCascades; ++c) {
				const float vertical = ctx.weight[c];
				if (vertical <= 0.0f)
					continue;
				const float horizontal = vertical * ctx.horizontalScale;
				SampleMirror(mirror0->grids[c], c, x, y, vertical, horizontal, a);
				SampleMirror(mirror1->grids[c], c, x, y, vertical, horizontal, b);
			}
			const float t = mirrorAlpha;
			out.dx = Mix(a.dx, b.dx, t);
			out.dy = Mix(a.dy, b.dy, t);
			out.dz = Mix(a.dz, b.dz, t);
			out.vx = Mix(a.vx, b.vx, t);
			out.vy = Mix(a.vy, b.vy, t);
			out.vz = Mix(a.vz, b.vz, t);
		}
		if (ctx.train.weight > 0.0f && shoreField && bathymetry) {
			// The phase varies over a hull: travel times and directions are read at each point, the amplitude is the context's.
			const Displacement train = ShoreTrain(shore, *shoreField, ctx.train, ShoreAt(static_cast<float>(x), static_cast<float>(y)), static_cast<float>(x), static_cast<float>(y));
			out.dx += train.dx;
			out.dy += train.dy;
			out.dz += train.dz;
			out.vx += train.vx;
			out.vy += train.vy;
			out.vz += train.vz;
		}
		return out;
	}

	void WaveSnapshot::ParcelDisplacements(const double* xs, const double* ys, size_t count, float waterZ, Displacement* out) const
	{
		for (size_t i = 0; i < count; ++i)
			out[i] = {};
		if (count == 0 || VerticalBound() <= 1.0f)
			return;
		const Context ctx = BuildContext(xs[0], ys[0], waterZ);
		for (size_t i = 0; i < count; ++i)
			out[i] = Evaluate(xs[i], ys[i], ctx);
	}

	WaveSnapshot::Sample WaveSnapshot::SampleAt(double x, double y, float waterZ) const
	{
		Sample out;
		out.originX = x;
		out.originY = y;
		if (VerticalBound() <= 1.0f)
			return out;
		const Context ctx = BuildContext(x, y, waterZ);

		// Find the rest position of the water that the horizontal displacement has carried above (x, y).
		double x0 = x, y0 = y;
		Displacement d;
		for (int it = 0; it < 2; ++it) {
			d = Evaluate(x0, y0, ctx);
			x0 = x - d.dx;
			y0 = y - d.dy;
		}
		d = Evaluate(x0, y0, ctx);

		out.height = d.dz;
		out.verticalVelocity = d.vz;
		out.velocityX = d.vx;
		out.velocityY = d.vy;
		out.originX = x0;
		out.originY = y0;
		return out;
	}

	// Clock

	void WaveClock::Advance(double dt, double x, double y, double z)
	{
		time += std::max(dt, 0.0);
		camX = x;
		camY = y;
		camZ = z;
	}

	void WaveClock::Fill(WaveSnapshot& snapshot) const
	{
		snapshot.time = time;
		snapshot.refX = camX;
		snapshot.refY = camY;
		snapshot.refZ = camZ;
	}
}
