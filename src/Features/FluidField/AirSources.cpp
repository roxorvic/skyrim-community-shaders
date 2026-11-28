#include "AirSources.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <string>
#include <string_view>
#include <unordered_set>

namespace FluidFieldSim
{
	namespace
	{
		/** @brief Slower than this (world units per second) stirs nothing. */
		constexpr float MIN_SPEED = 20.0f;
		/** @brief Faster than this between two steps is a teleport, not movement. */
		constexpr float MAX_SPEED = 1500.0f;
		/** @brief Share of a body part's own velocity it gives the fog round it, at strength 1. */
		constexpr float PUSH_SHARE = 0.08f;  // Little along the motion: actors part the fog to the sides rather than ploughing it
		/** @brief Speed at which an actor's shove on the fog is whole (a run). */
		constexpr float FULL_SHOVE_SPEED = 350.0f;
		/** @brief Parts higher than this above the feet are above the ground fog. */
		constexpr float MAX_HEIGHT_ABOVE_FEET = 140.0f;

		/** @brief A skeleton node that stirs the fog, and the radius it stirs (world units, at scale 1). */
		struct BodyPart
		{
			const char* node;
			float radius;
		};

		/** @brief The parts of a humanoid skeleton that move through ground fog: feet, lower legs and hips. */
		constexpr std::array<BodyPart, 5> HUMANOID_PARTS = { {
			{ "NPC L Foot [Lft ]", 12.0f },
			{ "NPC R Foot [Rft ]", 12.0f },
			{ "NPC L Calf [LClf]", 11.0f },
			{ "NPC R Calf [RClf]", 11.0f },
			{ "NPC Pelvis [Pelv]", 18.0f },
		} };

		/** @brief A leg's bones, hip to foot: each pair a capsule in the contact map. */
		constexpr std::array<std::array<const char*, 3>, 2> LEGS = { {
			{ "NPC L Thigh [LThg]", "NPC L Calf [LClf]", "NPC L Foot [Lft ]" },
			{ "NPC R Thigh [RThg]", "NPC R Calf [RClf]", "NPC R Foot [Rft ]" },
		} };
		/** @brief A leg capsule's radius at scale 1, world units. */
		constexpr float LEG_RADIUS = 9.0f;

		/** @brief Name parts of a creature's leg bones (lower case). */
		constexpr std::array<std::string_view, 9> LEG_NAMES = { "leg", "foot", "calf", "thigh", "toe", "hoof", "knee", "ankle", "paw" };
		/** @brief A creature leg capsule's radius at scale 1, world units. */
		constexpr float CREATURE_LEG_RADIUS = 6.0f;
		/** @brief 5k3 (Victor, 2026-11-27): a creature pushes by each leg's lowest end in place of its round body push, each
		 * LEG_SIZE of the body's radius wide (never under LEAST_PUSH, the splat's least drawn radius: 1.5 cells of 12 u), at this
		 * share of a body part's push, its velocity smoothed over LEG_SMOOTH seconds (lab 5k, horse at 360 and 720 u/s: the
		 * sharpest curvature stays under a humanoid's and the frame-to-frame change at its; steps-5k/lab5k/lab-*.txt). The most
		 * legs it pushes with. */
		constexpr float LEG_SIZE = 0.2f;
		constexpr float LEAST_PUSH = 18.0f;
		constexpr float LEG_PUSH_SHARE = 0.6f;  // 5l7: Victor, 2026-11-28: a nudge stronger
		constexpr float LEG_SMOOTH = 0.15f;
		constexpr std::size_t MOST_LEGS = 16;
		/** @brief 5k3: a creature's legs by its skeleton's shape (steps-5k/skel-legs.txt, vanilla creatures' bind poses): an end
		 * node at least MIN_LEG_DEPTH under the root (a limb, not a capsule or controller helper) within FOOT_REACH of the body's
		 * height over its feet is a foot; feet within JOIN of a leg's push radius are one (a paw's toes); a foot's bones up to
		 * LEG_TOP of the height are its leg's capsules. */
		constexpr float FOOT_REACH = 0.25f;
		constexpr float LEG_TOP = 0.4f;
		constexpr float JOIN = 0.5f;
		constexpr int MIN_LEG_DEPTH = 4;

		bool IsLegBone(RE::NiAVObject* a_object)
		{
			if (!a_object || !a_object->AsNode() || a_object->name.empty())
				return false;
			std::string name(a_object->name.c_str());
			std::transform(name.begin(), name.end(), name.begin(), [](unsigned char a_c) { return static_cast<char>(std::tolower(a_c)); });
			return std::ranges::any_of(LEG_NAMES, [&](std::string_view a_part) { return name.find(a_part) != std::string::npos; });
		}

		/** @brief A weapon's blade capsule radius; the push its tip's swing gives, as a share of the tip's speed. */
		constexpr float BLADE_RADIUS = 5.0f;
		constexpr float SWING_PUSH = 0.5f;
		/** @brief Projectiles: push as a share of their speed (capped), and their capsules' radii (arrows, others). */
		constexpr float PROJECTILE_PUSH = 0.3f;
		constexpr float MAX_PROJECTILE_PUSH = 400.0f;
		constexpr float ARROW_RADIUS = 6.0f;
		constexpr float SPELL_RADIUS = 18.0f;
		/** @brief 5l2: a beam's, cone's or flame's width (SolverTest 20's stream, where the elements' responses were set), and
		 * how far it reaches at most: its projectile's range (a beam's 3D spans the bolt, which made Sparks the widest stream). */
		constexpr float STREAM_RADIUS = 24.0f;
		/** @brief A projectile slower than this has landed (an arrow stuck in the ground): it no longer moves the fog. */
		constexpr float LANDED_SPEED = 50.0f;
		/** @brief Faster than this between two updates is a jump (spawned, reused), not flight. */
		constexpr float MAX_PROJECTILE_SPEED = 20000.0f;
		/** @brief How far below its path a projectile's wake parts the fog. */
		constexpr float PROJECTILE_WAKE = 100.0f;
		/** @brief An elemental spell's wake: its width (its cut and shove by its element: SolverCommon's SPELL_RESPONSE). */
		constexpr float WAKE_RADIUS = 50.0f;
		/** @brief Explosions shove for this long after they start, this hard, and cut this much (one no spell projectile was seen
		 * to carry: a trap's, a script's). */
		constexpr float BLAST_SECONDS = 0.4f;
		constexpr float BLAST_SHOVE = 900.0f;
		constexpr float BLAST_CUT = 0.6f;
		/** @brief A shout pushes this long, this far ahead, this fast. */
		constexpr float SHOUT_SECONDS = 0.8f;
		constexpr float SHOUT_REACH = 900.0f;
		constexpr float SHOUT_PUSH = 700.0f;
		/** @brief Fires: how fast the fog shoved from them flows, and the share of it cleared each step. */
		constexpr float HEAT_SHOVE = 150.0f;
		constexpr float HEAT_CUT = 0.12f;
		/** @brief 4z6: shedding (Shed): lobes a second per unit of speed over the width (Strouhal 0.2, two lobes a cycle); a
		 * still source (a fire, a beam, a blast) sheds this many lobes a second. */
		constexpr float SHED_RATE = 0.4f;
		constexpr float STILL_SHED = 0.5f;
		/** @brief A shedding seed for a source without a form, from where it is. */
		uint32_t SeedAt(float a_x, float a_y)
		{
			return static_cast<uint32_t>(static_cast<int32_t>(std::floor(a_x))) * 73856093u ^ static_cast<uint32_t>(static_cast<int32_t>(std::floor(a_y))) * 19349663u;
		}
		/** @brief A dead body's torso and limb capsule radii at scale 1, and the most bones a body counts. */
		constexpr float TORSO_RADIUS = 16.0f;
		constexpr float LIMB_RADIUS = 7.0f;
		constexpr uint32_t RAGDOLL_BONES = 48;

		/** @brief A skeleton's bone (humanoid "NPC ..." nodes; a creature's by its leg names too). */
		bool IsSkeletonBone(RE::NiAVObject* a_object)
		{
			return a_object && a_object->AsNode() && !a_object->name.empty() && (std::string_view(a_object->name.c_str()).starts_with("NPC ") || IsLegBone(a_object));
		}

		bool IsTorsoBone(const RE::NiAVObject* a_object)
		{
			const std::string_view name(a_object->name.c_str());
			return name.find("Spine") != std::string_view::npos || name.find("Pelvis") != std::string_view::npos || name.find("Neck") != std::string_view::npos;
		}

		/** @brief Explosions seen by the hook since the last update: where, how wide, how old, and its form. */
		struct Blast
		{
			RE::NiPoint3 position;
			float radius, age;
			const RE::TESForm* base;
		};
		std::mutex blastMutex;
		std::vector<Blast> blasts;
		std::vector<RE::ObjectRefHandle> shouters;  ///< Shouts cast since the last update (under blastMutex)
		/** @brief The hooks record only while the fog steps: each Update pushes this ahead (steady clock ticks), so
		 * nothing piles up where there is no fog. */
		std::atomic<std::chrono::steady_clock::rep> listenUntil{ 0 };
		constexpr std::chrono::seconds LISTEN_FOR{ 1 };
		constexpr std::size_t MOST_HEARD = 64;

		bool Listening()
		{
			return std::chrono::steady_clock::now().time_since_epoch().count() < listenUntil.load(std::memory_order_relaxed);
		}

		struct ExplosionUpdate
		{
			static void thunk(RE::Explosion* a_this, float a_delta)
			{
				func(a_this, a_delta);
				const auto& data = a_this->GetExplosionRuntimeData();
				if (data.age < BLAST_SECONDS && Listening()) {
					std::scoped_lock lock(blastMutex);
					if (blasts.size() < MOST_HEARD)
						blasts.push_back({ a_this->GetPosition(), data.radius, data.age, a_this->GetBaseObject() });
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct ShoutListener : RE::BSTEventSink<RE::TESSpellCastEvent>
		{
			RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*) override
			{
				const auto* spell = a_event ? RE::TESForm::LookupByID<RE::MagicItem>(a_event->spell) : nullptr;
				if (spell && a_event->object && spell->GetSpellType() == RE::MagicSystem::SpellType::kVoicePower && Listening()) {
					std::scoped_lock lock(blastMutex);
					if (shouters.size() < MOST_HEARD)
						shouters.push_back(a_event->object->GetHandle());
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		/** @brief 5k2: a spell's element, from its costliest effect: the resist it is checked against, else a vanilla damage
		 * keyword (mods reuse both); an absorb effect is a drain. Indexes SPELL_RESPONSE up to FROST. */
		enum Element : uint8_t
		{
			FIRE,
			SHOCK,
			FROST,
			NO_ELEMENT,
			DRAIN
		};
		Element Classify(RE::MagicItem* a_spell)
		{
			const auto* effect = a_spell->GetCostliestEffectItem();
			const auto* base = effect ? effect->baseEffect : nullptr;
			if (!base)
				return NO_ELEMENT;
			switch (base->data.resistVariable) {
			case RE::ActorValue::kResistFire:
				return FIRE;
			case RE::ActorValue::kResistShock:
				return SHOCK;
			case RE::ActorValue::kResistFrost:
				return FROST;
			default:
				break;
			}
			if (base->HasKeywordString("MagicDamageFire"))
				return FIRE;
			if (base->HasKeywordString("MagicDamageShock"))
				return SHOCK;
			if (base->HasKeywordString("MagicDamageFrost"))
				return FROST;
			return base->GetArchetype() == RE::EffectSetting::Archetype::kAbsorb ? DRAIN : NO_ELEMENT;
		}

		/** @brief Smallest whole-body radius, for creatures without the parts above. */
		constexpr float MIN_BODY_RADIUS = 24.0f;

		struct Candidate
		{
			RE::Actor* actor;
			float distanceSquared;
		};
	}

	AirSources::Bones& AirSources::BonesOf(RE::Actor& a_actor, RE::NiAVObject& a_root)
	{
		auto& found = bones[a_actor.GetFormID()];
		found.lastSeen = updateCounter;
		if (found.root.get() == &a_root)
			return found;
		found = Bones{};
		found.root.reset(&a_root);
		found.lastSeen = updateCounter;
		for (std::size_t i = 0; i < HUMANOID_PARTS.size(); i++)
			found.parts[i].reset(a_root.GetObjectByName(HUMANOID_PARTS[i].node));
		for (std::size_t l = 0; l < LEGS.size(); l++)
			for (std::size_t k = 0; k < 3; k++)
				found.legs[l][k].reset(a_root.GetObjectByName(LEGS[l][k]));
		found.attach[0].reset(a_root.GetObjectByName("WEAPON"));
		found.attach[1].reset(a_root.GetObjectByName("SHIELD"));
		return found;
	}

	void AirSources::Install()
	{
		static bool installed = false;
		if (installed)
			return;
		installed = true;
		stl::write_vfunc<0xA3, ExplosionUpdate>(RE::VTABLE_Explosion[0]);
		static ShoutListener listener;
		if (auto* events = RE::ScriptEventSourceHolder::GetSingleton())
			events->AddEventSink<RE::TESSpellCastEvent>(&listener);
	}

	void AirSources::Clear()
	{
		{
			std::scoped_lock lock(blastMutex);
			blasts.clear();
			shouters.clear();
		}
		shouts.clear();
		projectiles.clear();
		history.clear();
		bones.clear();
		pushers.clear();
		contacts.clear();
	}

	void AirSources::Update(const RE::NiPoint3& a_playerPos, float a_contactReach, float a_outerReach, float a_deltaTime, float a_strength, float a_shove, uint32_t a_maxMovers,
		const std::vector<HeatSource>& a_heat)
	{
		pushers.clear();
		contacts.clear();
		updateCounter++;
		if (!(a_deltaTime > 0.0f))
			return;
		clock += a_deltaTime;
		// The hooks listen while the fog steps; after a gap (no fog here, a pause) what they and the shouts held is stale
		const auto now = std::chrono::steady_clock::now();
		if (now.time_since_epoch().count() >= listenUntil.exchange((now + LISTEN_FOR).time_since_epoch().count())) {
			std::scoped_lock lock(blastMutex);
			blasts.clear();
			shouters.clear();
			shouts.clear();
		}

		std::vector<Candidate> candidates;
		const auto consider = [&](RE::Actor* a_actor) {
			if (!a_actor || !a_actor->Is3DLoaded() || a_actor->IsDisabled())
				return;
			const auto position = a_actor->GetPosition();
			if (std::abs(position.x - a_playerPos.x) > a_outerReach || std::abs(position.y - a_playerPos.y) > a_outerReach)
				return;
			candidates.push_back({ a_actor, a_playerPos.GetSquaredDistance(position) });
		};
		if (auto* processLists = RE::ProcessLists::GetSingleton()) {
			for (auto& handle : processLists->highActorHandles)
				consider(handle.get().get());
		}
		consider(RE::PlayerCharacter::GetSingleton());
		std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.distanceSquared < b.distanceSquared; });

		// One pusher per moving body part (or body), with history per actor and part
		float actorShed = 0.0f;  // 4z6: the actor's shedding, shared by its pushers
		const auto push = [&](uint64_t a_key, const RE::NiPoint3& a_position, float a_radius, float a_top, float a_share = 1.0f, float a_smooth = 0.0f) {
			auto& seen = history[a_key];
			const bool hasPrevious = seen.lastSeen == updateCounter - 1;
			const RE::NiPoint3 previous = seen.position;
			seen.position = a_position;
			seen.lastSeen = updateCounter;
			if (!hasPrevious || a_strength <= 0.0f)
				return;
			float vx = (a_position.x - previous.x) / a_deltaTime;
			float vy = (a_position.y - previous.y) / a_deltaTime;
			if (std::sqrt(vx * vx + vy * vy) > MAX_SPEED)
				return;
			// 5k3: a leg's swing and plant blend (no on and off each stride)
			if (a_smooth > 0.0f) {
				const float follow = 1.0f - std::exp(-a_deltaTime / a_smooth);
				seen.velocity[0] += (vx - seen.velocity[0]) * follow;
				seen.velocity[1] += (vy - seen.velocity[1]) * follow;
				vx = seen.velocity[0];
				vy = seen.velocity[1];
			}
			const float speed = std::sqrt(vx * vx + vy * vy);
			// A part at rest lets the fog settle back
			if (speed < MIN_SPEED)
				return;
			// From where it was to where it is: a fast part sweeps a line, not a dot
			pushers.push_back({ .from = { previous.x, previous.y },
				.to = { a_position.x, a_position.y },
				.radius = a_radius,
				.shove = a_share * a_shove * std::min(speed / FULL_SHOVE_SPEED, 1.0f),
				.velocity = { a_share * vx * PUSH_SHARE * a_strength, a_share * vy * PUSH_SHARE * a_strength },
				.cut = 0.0f,
				.bottom = std::min(a_position.z, previous.z) - a_radius,
				.top = a_top,
				.pad = actorShed });
		};
		const auto contact = [&](const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float a_radius, float a_bottom, float a_top) {
			contacts.push_back({ .from = { a_from.x, a_from.y }, .to = { a_to.x, a_to.y }, .radius = a_radius, .shove = 0.0f, .velocity = {}, .cut = 1.0f, .bottom = a_bottom, .top = a_top, .pad = 0.0f });
		};

		// TEMP mover log (4z1): once a second, what the player and their mount push, and the mount's leg bones
		static std::chrono::steady_clock::time_point nextMoverLog{};
		const bool moverLog = now >= nextMoverLog;
		if (moverLog)
			nextMoverLog = now + std::chrono::seconds(1);
		auto* player = RE::PlayerCharacter::GetSingleton();
		RE::NiPointer<RE::Actor> mount;
		if (moverLog && player && player->IsOnMount())
			(void)player->GetMount(mount);
		for (const auto& candidate : candidates) {
			auto* actor = candidate.actor;
			const std::size_t firstPusher = pushers.size();  // TEMP mover log
			const uint64_t actorKey = static_cast<uint64_t>(actor->GetFormID()) << 8;
			const float scale = actor->GetScale();
			const float feet = actor->GetPosition().z;
			auto* root = actor->Get3D(false);
			const auto actorPosition = actor->GetPosition();
			const bool close = candidate.distanceSquared < a_contactReach * a_contactReach;
			const auto boundMin = actor->GetBoundMin();
			const auto boundMax = actor->GetBoundMax();
			const float radius = std::max(0.5f * std::max(boundMax.x - boundMin.x, boundMax.y - boundMin.y) * scale, MIN_BODY_RADIUS);
			// 4z6: the actor's shedding, which all its pushers share: a phase that runs with its speed over its width
			auto& wake = history[actorKey | 0xFE];
			if (wake.lastSeen == updateCounter - 1) {
				const float speed = std::hypot(actorPosition.x - wake.position.x, actorPosition.y - wake.position.y) / a_deltaTime;
				if (speed < MAX_SPEED)
					wake.shed += SHED_RATE * speed / (2.0f * radius) * a_deltaTime;
			}
			wake.position = actorPosition;
			wake.lastSeen = updateCounter;
			actorShed = Shed(wake.shed, actor->GetFormID());
			bool skeleton = false;
			Bones* cached = root && close ? &BonesOf(*actor, *root) : nullptr;
			// A dead body's legs and parts come with its ragdoll's bones below
			const bool dead = actor->IsDead();
			if (cached) {
				for (std::size_t i = 0; i < HUMANOID_PARTS.size(); i++) {
					auto* node = cached->parts[i].get();
					if (!node)
						continue;
					skeleton = true;
					if (dead)
						continue;
					const auto& position = node->world.translate;
					if (position.z - feet <= MAX_HEIGHT_ABOVE_FEET * scale)
						push(actorKey | i, position, HUMANOID_PARTS[i].radius * scale, position.z + HUMANOID_PARTS[i].radius * scale);
				}
				// The legs as capsules, hip to knee and knee to foot
				for (const auto& leg : cached->legs) {
					for (int k = 0; k < 2; k++) {
						if (dead || !leg[k] || !leg[k + 1])
							continue;
						const auto& a = leg[k]->world.translate;
						const auto& b = leg[k + 1]->world.translate;
						const float r = LEG_RADIUS * scale;
						contact(a, b, r, std::min(a.z, b.z) - r, std::max(a.z, b.z) + r);
					}
				}
			}
			// A drawn weapon close by: the blade cuts, its swing pushes (D194 step 6)
			const auto* state = actor->AsActorState();
			if (cached && state && state->IsWeaponDrawn()) {
				for (const char* attach : { "WEAPON", "SHIELD" }) {
					auto* node = cached->attach[attach[0] == 'W' ? 0 : 1].get();
					if (!node || node->worldBound.radius < 8.0f)
						continue;
					const auto& grip = node->world.translate;
					const RE::NiPoint3 tip = node->worldBound.center * 2.0f - grip;
					const uint64_t key = actorKey | (attach[0] == 'W' ? 0x40 : 0x41);
					auto& seen = history[key];
					const bool hasPrevious = seen.lastSeen == updateCounter - 1;
					const RE::NiPoint3 previousTip = hasPrevious ? seen.position : tip;
					seen.position = tip;
					seen.lastSeen = updateCounter;
					contact(grip, tip, BLADE_RADIUS * scale, std::min(grip.z, tip.z) - BLADE_RADIUS, std::max(grip.z, tip.z) + BLADE_RADIUS);
					// The tip's sweep since the last step: a slash cuts a sheet, not a line
					contact(previousTip, tip, BLADE_RADIUS * scale, std::min(previousTip.z, tip.z) - BLADE_RADIUS, std::max(previousTip.z, tip.z) + BLADE_RADIUS);
					const RE::NiPoint3 swing = (tip - previousTip) / a_deltaTime;
					if (hasPrevious && swing.Length() > MIN_SPEED)
						pushers.push_back({ .from = { previousTip.x, previousTip.y }, .to = { tip.x, tip.y }, .radius = 20.0f * scale, .shove = 0.0f, .velocity = { swing.x * SWING_PUSH * a_strength, swing.y * SWING_PUSH * a_strength }, .cut = 0.0f, .bottom = std::min(previousTip.z, tip.z) - BLADE_RADIUS, .top = std::max(previousTip.z, tip.z) + BLADE_RADIUS, .pad = actorShed });
				}
			}
			// A dead body (a ragdoll): its skeleton's bones cut the fog, and push it while they move. Found once per body
			// (fingers left out); read where they are every step, so a body dragged or hit is followed at once
			if (cached && dead) {
				if (!cached->ragdollFound) {
					cached->ragdollFound = true;
					RE::BSVisit::TraverseScenegraphObjects(root, [&](RE::NiAVObject* a_object) {
						auto* parent = a_object->parent;
						if (cached->ragdoll.size() < RAGDOLL_BONES && a_object->AsNode() && parent && IsSkeletonBone(a_object) && IsSkeletonBone(parent) &&
							std::string_view(a_object->name.c_str()).find("Finger") == std::string_view::npos)
							cached->ragdoll.push_back({ RE::NiPointer<RE::NiAVObject>(parent), RE::NiPointer<RE::NiAVObject>(a_object), IsTorsoBone(a_object) });
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
				uint32_t bone = 0;
				for (const auto& [upper, lower, torso] : cached->ragdoll) {
					const auto& a = upper->world.translate;
					const auto& b = lower->world.translate;
					const float r = (torso ? TORSO_RADIUS : LIMB_RADIUS) * scale;
					contact(a, b, r, std::min(a.z, b.z) - r, std::max(a.z, b.z) + r);
					push(actorKey | (0x80 + bone++), b, r, b.z + r);
				}
			}
			// Creatures without a humanoid skeleton, and everyone farther out, by their whole body
			if (!skeleton) {
				const float top = feet + std::max(boundMax.z - boundMin.z, 40.0f) * scale;
				bool legsPush = false;  // 4z7: its legs push in place of its whole body
				const float legRadius = std::max(LEG_SIZE * radius, LEAST_PUSH * scale);
				if (cached && !cached->creatureLegsFound) {
					cached->creatureLegsFound = true;
					// 5k3: by shape, not by name (a horse's leg bones are anatomy, Humerus to Hoof: only its front right one says
					// "Leg", so 4z7 found one leg)
					const float height = std::max(boundMax.z - boundMin.z, 40.0f) * scale;
					std::string nodes;  // TEMP 5k3 log
					RE::BSVisit::TraverseScenegraphObjects(root, [&](RE::NiAVObject* a_object) {
						auto* node = a_object->AsNode();
						if (!node)
							return RE::BSVisit::BSVisitControl::kContinue;
						const auto& at = a_object->world.translate;
						nodes += std::format(" {} ({:.0f})", a_object->name.c_str(), at.z - feet);
						int depth = 0;
						for (const RE::NiAVObject* up = a_object; up && up != root; up = up->parent)
							depth++;
						const bool end = std::ranges::none_of(node->GetChildren(), [](const RE::NiPointer<RE::NiAVObject>& a_child) { return a_child && a_child->AsNode(); });
						if (!end || depth < MIN_LEG_DEPTH || at.z - feet > FOOT_REACH * height)
							return RE::BSVisit::BSVisitControl::kContinue;
						// The leg's bones as capsules, foot to hip
						for (RE::NiAVObject* bone = a_object; bone->parent && bone->parent != root && bone->parent->world.translate.z - feet <= LEG_TOP * height; bone = bone->parent)
							if (std::ranges::none_of(cached->creatureLegs, [&](const auto& a_pair) { return a_pair.second.get() == bone; }))
								cached->creatureLegs.emplace_back(RE::NiPointer<RE::NiAVObject>(bone->parent), RE::NiPointer<RE::NiAVObject>(bone));
						const auto foot = std::ranges::find_if(cached->creatureFeet, [&](const auto& a_ends) {
							return std::ranges::any_of(a_ends, [&](const auto& a_end) { return std::hypot(a_end->world.translate.x - at.x, a_end->world.translate.y - at.y) <= JOIN * legRadius; });
						});
						if (foot != cached->creatureFeet.end())
							foot->emplace_back(a_object);
						else if (cached->creatureFeet.size() < MOST_LEGS)
							cached->creatureFeet.emplace_back(1, RE::NiPointer<RE::NiAVObject>(a_object));
						return RE::BSVisit::BSVisitControl::kContinue;
					});
					// TEMP 5k3: once per race, every node and the legs found
					static std::unordered_set<RE::FormID> loggedRaces;
					if (const auto* race = actor->GetRace(); race && loggedRaces.insert(race->GetFormID()).second) {
						std::string legs;
						for (const auto& ends : cached->creatureFeet) {
							legs += " [";
							for (const auto& end : ends)
								legs += std::format(" {}", end->name.c_str());
							legs += " ]";
						}
						logger::info("[Fluid Field] TEMP 5k3 creature legs, race {:08X} {}: height {:.0f}, leg radius {:.1f}, {} legs:{}; {} capsules; nodes (over the feet):{}", race->GetFormID(), race->GetFormEditorID(), height, legRadius, cached->creatureFeet.size(), legs, cached->creatureLegs.size(), nodes);
					}
				}
				if (cached && (!cached->creatureLegs.empty() || !cached->creatureFeet.empty())) {
					const float r = CREATURE_LEG_RADIUS * scale;
					for (const auto& [upper, lower] : cached->creatureLegs) {
						const auto& a = upper->world.translate;
						const auto& b = lower->world.translate;
						contact(a, b, r, std::min(a.z, b.z) - r, std::max(a.z, b.z) + r);
					}
					// 5k3: each leg's lowest end pushes the fog round it, with its own (smoothed) motion
					legsPush = !dead && !cached->creatureFeet.empty();
					for (std::size_t leg = 0; leg < cached->creatureFeet.size() && legsPush; leg++) {
						const RE::NiAVObject* lowest = cached->creatureFeet[leg].front().get();
						for (const auto& foot : cached->creatureFeet[leg])
							if (foot->world.translate.z < lowest->world.translate.z)
								lowest = foot.get();
						const auto& position = lowest->world.translate;
						if (position.z - feet <= MAX_HEIGHT_ABOVE_FEET * scale)
							push(actorKey | (0x10 + leg), position, legRadius, top, LEG_PUSH_SHARE, LEG_SMOOTH);
					}
				} else if (close)
					contact(actorPosition, actorPosition, radius, feet - 10.0f, top);
				// No legs to push with (none found, dead, or past the contact radius): its whole body
				if (!legsPush)
					push(actorKey | 0xFF, actorPosition, radius, top);
			}
			// TEMP mover log (4z1)
			if (moverLog && (actor == player || actor == mount.get())) {
				const auto logMin = actor->GetBoundMin(), logMax = actor->GetBoundMax();
				std::string line = std::format("TEMP mover log, {} {:08X}: feet z {:.1f}, scale {:.2f}, skeleton {}, close {}, dead {}, bound {:.0f} x {:.0f} x {:.0f} (body radius {:.1f}), {} pushers",
					actor == player ? "player" : "mount", actor->GetFormID(), feet, scale, skeleton, close, dead, logMax.x - logMin.x, logMax.y - logMin.y, logMax.z - logMin.z,
					std::max(0.5f * std::max(logMax.x - logMin.x, logMax.y - logMin.y) * scale, MIN_BODY_RADIUS), pushers.size() - firstPusher);
				for (std::size_t k = firstPusher; k < pushers.size(); k++) {
					const auto& m = pushers[k];
					line += std::format("\n  pusher r {:.1f}, bottom {:.1f} and top {:.1f} over the feet, speed {:.0f}, shove {:.0f}", m.radius, m.bottom - feet, m.top - feet, std::hypot(m.to[0] - m.from[0], m.to[1] - m.from[1]) / a_deltaTime, m.shove);
				}
				if (cached) {
					for (std::size_t i = 0; i < HUMANOID_PARTS.size(); i++)
						if (auto* node = cached->parts[i].get())
							line += std::format("\n  part {} at {:.1f} over the feet", HUMANOID_PARTS[i].node, node->world.translate.z - feet);
					for (const auto& [upper, lower] : cached->creatureLegs)
						line += std::format("\n  leg bone {} (under {}) at {:.1f} over the feet", lower->name.c_str(), upper->name.c_str(), lower->world.translate.z - feet);
				}
				logger::info("{}", line);
			}
		}

		// Projectiles in flight: they push along their path and cut it
		if (auto* manager = RE::Projectile::Manager::GetSingleton()) {
			RE::BSSpinLockGuard lock(manager->projectileLock);
			for (const auto* list : { &manager->limited, &manager->unlimited }) {
				for (const auto& handle : *list) {
					const auto projectile = handle.get();
					if (!projectile)
						continue;
					const auto position = projectile->GetPosition();
					if (std::abs(position.x - a_playerPos.x) > a_outerReach || std::abs(position.y - a_playerPos.y) > a_outerReach)
						continue;
					// 5k2: its spell's element, once per spell; the explosion it carries answers as it does
					const auto& launched = projectile->GetProjectileRuntimeData();
					Element element = NO_ELEMENT;
					if (launched.spell) {
						const auto [at, added] = elements.try_emplace(launched.spell, NO_ELEMENT);
						if (added)
							at->second = Classify(launched.spell);
						element = static_cast<Element>(at->second);
						if (launched.explosion)
							blastElements[launched.explosion] = element;
					}
					// Beams and flames stand at the caster while they reach out: by their 3D's extent, moving or not
					if (projectile->As<RE::BeamProjectile>() || projectile->As<RE::ConeProjectile>() || projectile->As<RE::FlameProjectile>()) {
						const auto* root = projectile->Get3D();
						// 5k2: only an elemental one stirs the fog
						if (!root || root->worldBound.radius < 1.0f || element >= NO_ELEMENT)
							continue;
						RE::NiPoint3 reach = root->worldBound.center * 2.0f - position;
						const auto* base = projectile->GetProjectileBase();
						const float length = reach.GetDistance(position);
						if (base && length > base->data.range)
							reach = position + (reach - position) * (base->data.range / length);
						const float r = STREAM_RADIUS;
						// TEMP 5l2: once per spell, what its 3D gave before
						if (streamsLogged.insert(launched.spell).second)
							logger::info("[Fluid Field] TEMP 5l2 stream {:08X} {}: element {}, 3D radius {:.0f}, reach {:.0f} (range {:.0f})", launched.spell->GetFormID(), projectile->As<RE::BeamProjectile>() ? "beam" : projectile->As<RE::ConeProjectile>() ? "cone" :
																																																																   "flame",
								static_cast<int>(element), root->worldBound.radius, length, base ? base->data.range : -1.0f);
						pushers.push_back({ .from = { position.x, position.y }, .to = { reach.x, reach.y }, .radius = r, .shove = SPELL_RESPONSE[element].shove * a_strength, .velocity = {}, .cut = SPELL_RESPONSE[element].cut, .bottom = std::min(position.z, reach.z) - r - PROJECTILE_WAKE, .top = std::max(position.z, reach.z) + r, .pad = Shed(clock * STILL_SHED, projectile->GetFormID()) });
						continue;
					}
					// Its motion since the last update: a landed one (an arrow stuck in the ground) no longer touches the fog
					auto& [last, seen] = projectiles[projectile->GetFormID()];
					const bool tracked = seen == updateCounter - 1;
					const RE::NiPoint3 from = last;
					last = position;
					seen = updateCounter;
					const RE::NiPoint3 velocity = (position - from) / a_deltaTime;
					const float speed = velocity.Length();
					if (!tracked || speed < LANDED_SPEED || speed > MAX_PROJECTILE_SPEED)
						continue;
					const bool arrow = projectile->As<RE::ArrowProjectile>() != nullptr;
					// 5k2: a drain touches no fog; a spell with no element pushes as an arrow, as wide as it is
					if (!arrow && element == DRAIN)
						continue;
					const bool wake = !arrow && element < NO_ELEMENT;
					const auto* form = projectile->GetProjectileBase();
					const float r = arrow ? ARROW_RADIUS : wake ? SPELL_RADIUS :
					                                              std::clamp(form ? form->data.collisionRadius : ARROW_RADIUS, ARROW_RADIUS, SPELL_RADIUS);
					const SpellResponse response = wake ? SPELL_RESPONSE[element] : SpellResponse{ 0.0f, 0.0f };
					const float width = wake ? WAKE_RADIUS : r * 2.0f;
					const float share = speed > 0.0f ? std::min(speed * PROJECTILE_PUSH, MAX_PROJECTILE_PUSH) / speed * a_strength : 0.0f;
					// Its wake parts the fog under its path too, and an elemental spell's heat, charge or chill thins it
					pushers.push_back({ .from = { from.x, from.y }, .to = { position.x, position.y }, .radius = width, .shove = response.shove * a_strength, .velocity = { velocity.x * share, velocity.y * share }, .cut = response.cut, .bottom = std::min(from.z, position.z) - r - PROJECTILE_WAKE, .top = std::max(from.z, position.z) + r, .pad = Shed(clock * SHED_RATE * speed / (2.0f * width), projectile->GetFormID()) });
					if (a_playerPos.GetSquaredDistance(position) < a_contactReach * a_contactReach)
						contact(from, position, r, std::min(from.z, position.z) - r, std::max(from.z, position.z) + r);
				}
			}
		}
		// Explosions and shouts the hooks saw
		std::vector<Blast> newBlasts;
		{
			std::scoped_lock lock(blastMutex);
			newBlasts.swap(blasts);
			for (const auto& shouter : shouters)
				shouts.emplace_back(shouter, SHOUT_SECONDS);
			shouters.clear();
		}
		for (const auto& blast : newBlasts) {
			// 5k2: by the element of the spell whose projectile carried it
			const auto known = blastElements.find(blast.base);
			const uint8_t element = known != blastElements.end() ? known->second : NO_ELEMENT;
			if (element == DRAIN)
				continue;
			const SpellResponse response = element < NO_ELEMENT ? BLAST_RESPONSE[element] : SpellResponse{ known != blastElements.end() ? 0.0f : BLAST_CUT, BLAST_SHOVE };
			const float r = std::max(blast.radius * 0.5f, 60.0f);
			const float fade = 1.0f - blast.age / BLAST_SECONDS;
			pushers.push_back({ .from = { blast.position.x, blast.position.y }, .to = { blast.position.x, blast.position.y }, .radius = r, .shove = response.shove * fade * a_strength, .velocity = {}, .cut = response.cut * fade, .bottom = blast.position.z - blast.radius, .top = blast.position.z + blast.radius, .pad = Shed(clock * STILL_SHED, SeedAt(blast.position.x, blast.position.y)) });
		}
		for (auto& [shouter, left] : shouts) {
			const auto ref = shouter.get();
			left -= a_deltaTime;
			if (!ref)
				continue;
			// A cone ahead: four pushers, wider and farther out
			const float heading = ref->GetAngleZ();
			const float dx = std::sin(heading), dy = std::cos(heading);
			const auto origin = ref->GetPosition();
			for (int k = 1; k <= 4; k++) {
				const float along = SHOUT_REACH * k / 4.0f, r = 40.0f + along * 0.3f;
				pushers.push_back({ .from = { origin.x + dx * along * 0.75f, origin.y + dy * along * 0.75f }, .to = { origin.x + dx * along, origin.y + dy * along }, .radius = r, .shove = 200.0f * a_strength, .velocity = { dx * SHOUT_PUSH * a_strength, dy * SHOUT_PUSH * a_strength }, .cut = 0.1f, .bottom = origin.z - 50.0f, .top = origin.z + 200.0f, .pad = Shed(clock * SHED_RATE * SHOUT_PUSH / (2.0f * r), ref->GetFormID() + static_cast<uint32_t>(k)) });
			}
		}
		std::erase_if(shouts, [](const auto& a_shout) { return a_shout.second <= 0.0f; });

		// Fires: their heat dries the air, so the fog clears round them (down to well under a fire on a raised base, a forge); a
		// gentle outward push churns the edge, which lifts it
		for (const auto& fire : a_heat) {
			if (std::abs(fire.x - a_playerPos.x) > a_outerReach || std::abs(fire.y - a_playerPos.y) > a_outerReach)
				continue;
			pushers.push_back({ .from = { fire.x, fire.y }, .to = { fire.x, fire.y }, .radius = fire.radius, .shove = HEAT_SHOVE, .velocity = {}, .cut = HEAT_CUT, .bottom = fire.z - 200.0f, .top = fire.z + 200.0f, .pad = Shed(clock * STILL_SHED, SeedAt(fire.x, fire.y)) });
		}

		// Over the cap, the nearest to the player stay, whatever they are (a fire at hand before an actor far off)
		gathered = { pushers.size(), contacts.size() };
		for (auto* movers : { &pushers, &contacts }) {
			if (movers->size() <= a_maxMovers)
				continue;
			std::ranges::nth_element(*movers, movers->begin() + a_maxMovers, {}, [&](const Mover& a_mover) {
				const float dx = 0.5f * (a_mover.from[0] + a_mover.to[0]) - a_playerPos.x, dy = 0.5f * (a_mover.from[1] + a_mover.to[1]) - a_playerPos.y;
				return dx * dx + dy * dy;
			});
			movers->resize(a_maxMovers);
		}

		std::erase_if(bones, [&](const auto& a_entry) { return updateCounter - a_entry.second.lastSeen > FORGET_AFTER; });
		std::erase_if(projectiles, [&](const auto& a_entry) { return updateCounter - a_entry.second.second > 1; });
		for (auto it = history.begin(); it != history.end();) {
			if (updateCounter - it->second.lastSeen > FORGET_AFTER)
				it = history.erase(it);
			else
				++it;
		}
	}
}
