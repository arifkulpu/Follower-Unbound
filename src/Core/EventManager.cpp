#include "Core/EventManager.h"
#include "UI/PrismaUIManager.h"
#include "AI/LootManager.h"
#include "AI/CombatTracker.h"
#include "AI/ConsumableAI.h"
#include "Core/FollowerManager.h"
#include "Core/Settings.h"
#include "AI/DroppedItemRecovery.h"
#include "AI/ItemEvaluator.h"
#include "Economy/EconomyManager.h"
#include "UI/NotificationManager.h"
#include "AI/MountManager.h"
#include "RE/T/TESFlora.h"
#include "KingCore/KingCoreAPI.h"

namespace FollowerUnbound
{
    namespace
    {
        void NotifyKingCoreFollowersRested(KingCore::RestEventType a_type)
        {
            auto* messaging = SKSE::GetMessagingInterface();
            auto* calendar = RE::Calendar::GetSingleton();
            if (!messaging || !calendar) return;
            KingCore::FollowerRestEvent event{};
            event.apiVersion = KingCore::API_VERSION;
            event.type = a_type;
            event.gameDaysPassed = calendar->GetDaysPassed();
            messaging->Dispatch(KingCore::MESSAGE_TYPE_FOLLOWER_RESTED, &event, sizeof(event), "KingCore");
        }

        // "ore" gibi kısa kelimeler "core", "store", "score" içinde de geçer: tam kelime eşleşmesi.
        bool ContainsWholeWord(const std::string& text, std::string_view word)
        {
            size_t pos = 0;
            while ((pos = text.find(word, pos)) != std::string::npos) {
                const bool leftOk = pos == 0 || !std::isalpha(static_cast<unsigned char>(text[pos - 1]));
                const size_t end = pos + word.size();
                const bool rightOk = end >= text.size() || !std::isalpha(static_cast<unsigned char>(text[end]));
                if (leftOk && rightOk) return true;
                ++pos;
            }
            return false;
        }

        bool IsOreOrGem(RE::TESBoundObject* item)
        {
            if (!item) return false;
            auto* misc = item->As<RE::TESObjectMISC>();
            if (!misc) return false;

            if (auto* kw = misc->As<RE::BGSKeywordForm>()) {
                if (kw->HasKeywordID(0x000914ED)) return true; // VendorItemGem
                if (kw->HasKeywordID(0x000914EA)) { // VendorItemOreIngot
                    std::string name = misc->GetName() ? misc->GetName() : "";
                    std::transform(name.begin(), name.end(), name.begin(), ::tolower);
                    if (name.find("ingot") == std::string::npos && name.find("külçe") == std::string::npos && name.find("kulce") == std::string::npos) {
                        return true;
                    }
                }
            }
            std::string name = misc->GetName() ? misc->GetName() : "";
            std::transform(name.begin(), name.end(), name.begin(), ::tolower);
            if (ContainsWholeWord(name, "ore") || name.find("cevher") != std::string::npos || name.find("maden") != std::string::npos || name.find("stalhrim") != std::string::npos) {
                return true;
            }
            return false;
        }

        bool IsFirewood(RE::TESBoundObject* item)
        {
            if (!item) return false;
            if (item->GetFormID() == 0x0006F993) return true;
            if (auto* misc = item->As<RE::TESObjectMISC>()) {
                if (auto* kw = misc->As<RE::BGSKeywordForm>()) {
                    if (kw->HasKeywordID(0x0008F959)) return true; // VendorItemFirewood
                }
                std::string name = misc->GetName() ? misc->GetName() : "";
                std::transform(name.begin(), name.end(), name.begin(), ::tolower);
                if (name.find("firewood") != std::string::npos || name.find("yakacak") != std::string::npos || name.find("odun") != std::string::npos) {
                    return true;
                }
            }
            return false;
        }
    }

    void EventManager::Register()
    {
        auto ui = RE::UI::GetSingleton();
        if (ui) {
            ui->AddEventSink<RE::MenuOpenCloseEvent>(this);
            logger::info("Registered MenuOpenCloseEvent sink.");
        }

        auto scriptSource = RE::ScriptEventSourceHolder::GetSingleton();
        if (scriptSource) {
            scriptSource->AddEventSink<RE::TESCombatEvent>(this);
            logger::info("Registered TESCombatEvent sink.");
            scriptSource->AddEventSink<RE::TESContainerChangedEvent>(this);
            logger::info("Registered TESContainerChangedEvent sink for dropped follower items.");
            scriptSource->AddEventSink<RE::TESHitEvent>(this);
            logger::info("Registered TESHitEvent sink.");
            scriptSource->AddEventSink<RE::TESWaitStopEvent>(this);
            logger::info("Registered TESWaitStopEvent sink.");
            scriptSource->AddEventSink<RE::TESSleepStopEvent>(this);
            logger::info("Registered TESSleepStopEvent sink.");
            scriptSource->AddEventSink<RE::TESFastTravelEndEvent>(this);
            logger::info("Registered TESFastTravelEndEvent sink.");
            scriptSource->AddEventSink<RE::TESCellFullyLoadedEvent>(this);
            logger::info("Registered TESCellFullyLoadedEvent sink.");
            scriptSource->AddEventSink<RE::TESDeathEvent>(this);
            logger::info("Registered TESDeathEvent sink.");
            scriptSource->AddEventSink<RE::TESEquipEvent>(this);
            logger::info("Registered TESEquipEvent sink.");
        }

        auto modCallbackSource = SKSE::GetModCallbackEventSource();
        if (modCallbackSource) {
            modCallbackSource->AddEventSink(this);
            logger::info("Registered ModCallbackEvent sink for OStim integration.");
        }

        // InputEvent is handled exclusively via SKSEMenuFramework in PrismaUIManager (matching ClassBound)
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
    {
        if (!a_event) return RE::BSEventNotifyControl::kContinue;

        // Sadece belirli oyuncu menüleri kapandığında kontrol yap.
        // DialogueMenu, Console, HUDMenu, Loading Menu, Fader Menu gibi menüler
        // Scaleform çökmelerine veya animasyon çakışmalarına yol açmamak için kesinlikle hariç tutulmalıdır.
        auto mName = a_event->menuName;

        if (mName == RE::ContainerMenu::MENU_NAME) {
            if (a_event->opening) {
                _lastContainerOpened = 0;
                const auto handle = RE::ContainerMenu::GetTargetRefHandle();
                auto target = RE::TESObjectREFR::LookupByHandle(handle);
                if (target) {
                    auto* actor = target->As<RE::Actor>();
                    // Asla canlı aktörleri (özellikle diyalogla takas yapılan takipçileri) veya yaşayan NPC'leri kaydetme
                    if (actor) {
                        if (actor->IsDead() && !FollowerManager::GetSingleton()->IsFollower(actor->GetFormID())) {
                            _lastContainerOpened = target->GetFormID();
                        }
                    } else {
                        _lastContainerOpened = target->GetFormID();
                    }
                }
            } else {
                RE::FormID containerID = _lastContainerOpened;
                if (containerID != 0) {
                    auto* target = RE::TESForm::LookupByID<RE::TESObjectREFR>(containerID);
                    if (target) {
                        auto* actor = target->As<RE::Actor>();
                        if (!actor || (actor->IsDead() && !FollowerManager::GetSingleton()->IsFollower(actor->GetFormID()))) {
                            LootManager::GetSingleton()->QueuePlayerLootDistribution(containerID);
                            LootManager::GetSingleton()->ScheduleProcessing();
                        }
                    }
                }
                _lastContainerOpened = 0;
            }
        }

        if (!a_event->opening) {
            // Konteyner / Envanter menüsü kapandı: 3 saniye sonra takipçiler yemek/içmek için hazır olacak
            if (mName == RE::InventoryMenu::MENU_NAME || mName == RE::ContainerMenu::MENU_NAME) {
                ConsumableAI::GetSingleton()->NotifyInventoryClosed();
            }

            // Güvenli menü filtrelemesi: Sadece oyuncunun doğrudan etkileşimde bulunduğu
            // ve diyalog dışı kalan ana menüler kapandığında ihtiyaçları tetikle.
            bool isSafeMenu = (mName == RE::InventoryMenu::MENU_NAME ||
                               mName == RE::ContainerMenu::MENU_NAME ||
                               mName == RE::JournalMenu::MENU_NAME ||
                               mName == RE::MapMenu::MENU_NAME ||
                               mName == RE::MagicMenu::MENU_NAME ||
                               mName == RE::TweenMenu::MENU_NAME ||
                               mName == RE::FavoritesMenu::MENU_NAME ||
                               mName == RE::BarterMenu::MENU_NAME ||
                               mName == RE::GiftMenu::MENU_NAME);

            if (isSafeMenu) {
                // Oyuncu o anda diyalogda değilse güncelle
                auto ui = RE::UI::GetSingleton();
                if (!ui || !ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME)) {
                    FollowerManager::GetSingleton()->UpdateGameTimeNeeds();
                }
            }
        }

        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESCombatEvent* a_event, RE::BSTEventSource<RE::TESCombatEvent>*)
    {
        if (!a_event || !a_event->actor) return RE::BSEventNotifyControl::kContinue;

        auto actor = a_event->actor->As<RE::Actor>();
        if (!actor) return RE::BSEventNotifyControl::kContinue;
        auto target = a_event->targetActor ? a_event->targetActor->As<RE::Actor>() : nullptr;

        // ── CombatTracker: düşman cesetleri burada işaretlenir ──
        // Oyuncuya/takipçiye savaşan aktörler "hostile participant" olarak kaydedilir;
        // savaş bitince geçici kayıt temizlenir (ölü düşman kaydı korunur).
        auto tracker = CombatTracker::GetSingleton();
        if (a_event->newState == RE::ACTOR_COMBAT_STATE::kCombat) {
            tracker->NotifyCombatStart(actor, target);
            MountManager::GetSingleton()->Update();
        } else {
            tracker->NotifyCombatActivity(actor, target);
        }

        auto manager = FollowerManager::GetSingleton();
        if (manager->IsFollower(actor->GetFormID())) {
            auto profile = manager->GetProfile(actor->GetFormID());
            if (profile) {
                if (a_event->newState == RE::ACTOR_COMBAT_STATE::kCombat) {
                    profile->currentState = FollowerState::Combat;
                    ConsumableAI::GetSingleton()->NotifyCombatStarted(actor);
                    if (auto* tasks = SKSE::GetTaskInterface()) {
                        const auto fid = actor->GetFormID();
                        tasks->AddTask([fid]() {
                            auto* fm = FollowerManager::GetSingleton();
                            auto* a = RE::TESForm::LookupByID<RE::Actor>(fid);
                            auto p = fm->GetProfile(fid);
                            if (a && p && a->IsInCombat() && !p->isAnimal) {
                                ConsumableAI::GetSingleton()->UpdateCombatConsumables(a, *p);
                            }
                        });
                    }
                } else if (a_event->newState == RE::ACTOR_COMBAT_STATE::kNone) {
                    profile->currentState = FollowerState::PostCombat;
                    // Savaş bittiğinde oyuncunun atadığı Asli silaha dönmesini sağla
                    // Olay dinleyicisi içinde ekipman değiştirme çakışma/çökme riski taşır:
                    // görev kuyruğuna ertele (3 sn'lik cooldown'a takılmaması için ignoreCooldown).
                    if (auto* tasks = SKSE::GetTaskInterface()) {
                        const auto fid = actor->GetFormID();
                        tasks->AddTask([fid]() {
                            auto* fm = FollowerManager::GetSingleton();
                            auto* a = RE::TESForm::LookupByID<RE::Actor>(fid);
                            auto p = fm->GetProfile(fid);
                            if (a && p && !a->IsInCombat()) fm->EnforceAssignedLoadout(a, *p, true);
                        });
                    }
                    // Savaş bitti: yeme/içme birkaç saniye geciktirilir
                    ConsumableAI::GetSingleton()->NotifyCombatEnded(actor->GetFormID());
                    tracker->NotifyCombatEnd(actor);
                }
            }
        } else if (actor->IsPlayerRef() && a_event->newState == RE::ACTOR_COMBAT_STATE::kNone) {
            tracker->NotifyCombatEnd(actor);
        }

        // Savaş tamamen bittiyse (oyuncu ve takipçiler savaşta değilse) savaş sırasında ölen düşmanları otomatik yağma kuyruğuna al
        if (a_event->newState == RE::ACTOR_COMBAT_STATE::kNone && Settings::GetSingleton()->autoLootCorpses) {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (player && !player->IsInCombat()) {
                bool anyFollowerInCombat = false;
                for (auto* f : manager->GetActiveFollowers()) {
                    if (f && f->IsInCombat()) {
                        anyFollowerInCombat = true;
                        break;
                    }
                }
                if (!anyFollowerInCombat) {
                    auto casualties = tracker->GetAndClearCasualties();
                    // Savaş sonrası oyuncunun cesetleri önce kendisinin incelemesi için 8 saniyelik doğal bekleme süresi
                    const uint32_t postCombatDelayMs = 8000;
                    for (auto corpseID : casualties) {
                        auto* corpseRef = RE::TESForm::LookupByID<RE::TESObjectREFR>(corpseID);
                        if (!corpseRef) continue;
                        if (player->GetPosition().GetDistance(corpseRef->GetPosition()) <= 3000.0f) {
                            logger::info("EventManager: Post-combat casualty {:08X} queued for follower looting (delayed {}ms).", corpseID, postCombatDelayMs);
                            LootManager::GetSingleton()->QueuePlayerLootDistribution(corpseID, postCombatDelayMs);
                        }
                    }
                    if (!casualties.empty()) {
                        LootManager::GetSingleton()->ScheduleProcessing();
                    }
                }
            }
        }

        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESContainerChangedEvent* a_event,
        RE::BSTEventSource<RE::TESContainerChangedEvent>*)
    {
        if (!a_event || a_event->baseObj == 0) {
            return RE::BSEventNotifyControl::kContinue;
        }

        // Share ingredient stacks when they actually enter the player's inventory.
        // The container-change event is more reliable than flora-specific harvest
        // callbacks and also covers pickable mushrooms/eggs and mod ingredients.
        auto* player = RE::PlayerCharacter::GetSingleton();
        const auto playerID = player ? player->GetFormID() : 0;

        // Oyuncudan takipçiye verilen silah ve zırhları otomatik korumalı (PROTECTED) yap:
        // Takipçi bunları tüccara satamaz; oyuncu isterse Equipment arayüzünden korumayı kaldırabilir.
        if (playerID && a_event->oldContainer == playerID && a_event->newContainer != 0) {
            auto* manager = FollowerManager::GetSingleton();
            if (manager && manager->IsFollower(a_event->newContainer)) {
                if (auto profile = manager->GetProfile(a_event->newContainer)) {
                    if (auto* boundObj = RE::TESForm::LookupByID<RE::TESBoundObject>(a_event->baseObj)) {
                        if (boundObj->As<RE::TESObjectWEAP>() || boundObj->As<RE::TESObjectARMO>()) {
                            profile->ProtectItem(a_event->baseObj, true);
                            logger::info("Player gave {} to follower {:08X}; auto-protected from sale.",
                                boundObj->GetName() ? boundObj->GetName() : "Item", a_event->newContainer);
                        }
                    }
                }
            }
        }

        if (playerID && a_event->newContainer == playerID) {
            auto* ui = RE::UI::GetSingleton();
            const bool inMenu = ui && (ui->IsMenuOpen(RE::BarterMenu::MENU_NAME) || ui->IsMenuOpen(RE::ContainerMenu::MENU_NAME));

            // Gold purse / loose world gold bonus split:
            // Player keeps 100% of the gold, and active followers get equal bonus shares.
            if (!inMenu && a_event->baseObj == 0x0000000F && a_event->oldContainer == 0) {
                const auto totalGold = a_event->itemCount;
                if (totalGold > 0) {
                    if (auto* tasks = SKSE::GetTaskInterface()) {
                        tasks->AddTask([totalGold]() {
                            auto* manager = FollowerManager::GetSingleton();
                            if (!manager) return;
                            auto followers = manager->GetActiveFollowers();
                            followers.erase(std::remove_if(followers.begin(), followers.end(), [](RE::Actor* actor) {
                                return !actor || actor->IsDead() || FollowerManager::IsAnimalActor(actor);
                            }), followers.end());
                            if (followers.empty()) return;

                            const int32_t share = totalGold / static_cast<int32_t>(followers.size());
                            if (share <= 0) return;

                            auto* goldItem = RE::TESForm::LookupByID<RE::TESBoundObject>(0x0000000F);
                            if (!goldItem) return;

                            for (auto* follower : followers) {
                                follower->AddObjectToContainer(goldItem, nullptr, share, nullptr);
                                EconomyManager::GetSingleton()->AddGold(follower->GetFormID(), share);
                            }
                            if (Settings::GetSingleton()->notifyLoot) {
                                NotificationManager::GetSingleton()->ShowHUDMessage(
                                    std::format("Altın paylaşıldı: Takipçilerin her biri {} altın aldı.", share));
                            }
                            logger::info("GoldPurseShare: Player found {} gold; gave {} bonus gold each to {} active followers.",
                                totalGold, share, followers.size());
                        });
                    }
                }
            }

            // Mining ore/gems and chopping firewood:
            // Followers receive matching amounts of the harvested resources.
            if (!inMenu && a_event->baseObj != 0x0000000F && a_event->oldContainer == 0) {
                const auto resourceID = static_cast<RE::FormID>(a_event->baseObj);
                auto* resourceItem = RE::TESForm::LookupByID<RE::TESBoundObject>(resourceID);
                const auto resourceCount = std::clamp(std::abs(a_event->itemCount), 1, 50);
                if (resourceItem && (IsOreOrGem(resourceItem) || IsFirewood(resourceItem))) {
                    if (auto* tasks = SKSE::GetTaskInterface()) {
                        tasks->AddTask([resourceID, resourceCount]() {
                            auto* item = RE::TESForm::LookupByID<RE::TESBoundObject>(resourceID);
                            auto* manager = FollowerManager::GetSingleton();
                            if (!item || !manager) return;
                            auto followers = manager->GetActiveFollowers();
                            followers.erase(std::remove_if(followers.begin(), followers.end(), [](RE::Actor* actor) {
                                return !actor || actor->IsDead() || FollowerManager::IsAnimalActor(actor);
                            }), followers.end());
                            if (followers.empty()) return;

                            for (auto* follower : followers) {
                                follower->AddObjectToContainer(item, nullptr, resourceCount, nullptr);
                            }
                            if (Settings::GetSingleton()->notifyLoot) {
                                NotificationManager::GetSingleton()->ShowHUDMessage(
                                    std::format("Madencilik/Odun: Takipçilere {}x {} verildi.", resourceCount, item->GetName()));
                            }
                            logger::info("ResourceShare: Player gathered {}x {}; gave matching amount to {} followers.",
                                resourceCount, item->GetName(), followers.size());
                        });
                    }
                }
            }

            const auto ingredientID = static_cast<RE::FormID>(a_event->baseObj);
            auto* ingredient = RE::TESForm::LookupByID<RE::TESBoundObject>(ingredientID);
            const auto harvestedCount = std::clamp(std::abs(a_event->itemCount), 1, 50);
            // Yalnızca dünyadan toplanan (oldContainer==0) ve menü dışı malzemeler paylaşılır;
            // satıcıdan alma / sandıktan alma / takipçiden geri alma kopya üretmesin.
            if (!inMenu && a_event->oldContainer == 0 && ingredient && ingredient->As<RE::IngredientItem>()) {
                if (auto* tasks = SKSE::GetTaskInterface()) {
                    tasks->AddTask([ingredientID, harvestedCount]() {
                        auto* item = RE::TESForm::LookupByID<RE::TESBoundObject>(ingredientID);
                        auto* manager = FollowerManager::GetSingleton();
                        if (!item || !manager) return;
                        auto followers = manager->GetActiveFollowers();
                        followers.erase(std::remove_if(followers.begin(), followers.end(), [](RE::Actor* actor) {
                            return !actor || actor->IsDead() || FollowerManager::IsAnimalActor(actor);
                        }), followers.end());
                        if (followers.empty()) {
                            logger::info("HarvestShare: picked up {}x {}, but no active followers were eligible.", harvestedCount, item->GetName());
                            return;
                        }

                        static std::unordered_map<RE::FormID, size_t> nextRecipient;
                        auto& cursor = nextRecipient[ingredientID];
                        int32_t distributed = 0;
                        for (int32_t i = 0; i < harvestedCount; ++i) {
                            bool assigned = false;
                            for (size_t attempt = 0; attempt < followers.size(); ++attempt) {
                                auto* recipient = followers[cursor % followers.size()];
                                cursor = (cursor + 1) % followers.size();
                                auto profile = manager->GetProfile(recipient->GetFormID());
                                if (!profile) continue;
                                const auto cap = std::clamp(profile->preferences.maxPotionFlowers, 1u, 50u);
                                const auto current = ItemEvaluator::GetItemCount(recipient, item);
                                const auto grant = std::min<int32_t>(1, std::max(0, static_cast<int32_t>(cap) - current));
                                if (grant <= 0) continue;
                                recipient->AddObjectToContainer(item, nullptr, grant, nullptr);
                                ++distributed;
                                assigned = true;
                                break;
                            }
                            if (!assigned) break;
                        }

                        if (distributed > 0) {
                            const auto message = std::format("Followers collected {}x {}.", distributed, item->GetName());
                            NotificationManager::GetSingleton()->ShowHUDMessage(message);
                            logger::info("HarvestShare: distributed {}/{}x {} among {} active followers (per-item cap applies).",
                                distributed, harvestedCount, item->GetName(), followers.size());
                        } else {
                            logger::info("HarvestShare: picked up {}x {}, but all followers are at their per-item caps.", harvestedCount, item->GetName());
                        }
                    });
                } else {
                    logger::warn("HarvestShare: SKSE task interface unavailable for {}.", ingredient->GetName());
                }
            }

            // QuickLoot / Direct Loot detection:
            // When the player loots an item directly from a dead NPC (or container)
            // without necessarily opening the full ContainerMenu, queue the dead NPC/container
            // for followers to inspect and share the remainder.
            if (a_event->oldContainer != 0 && a_event->oldContainer != playerID && Settings::GetSingleton()->autoLootCorpses) {
                auto* sourceRef = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_event->oldContainer);
                auto* sourceActor = sourceRef ? sourceRef->As<RE::Actor>() : nullptr;
                if (sourceActor && sourceActor->IsDead() && !FollowerManager::GetSingleton()->IsFollower(sourceActor->GetFormID())) {
                    LootManager::GetSingleton()->QueuePlayerLootDistribution(sourceActor->GetFormID());
                    LootManager::GetSingleton()->ScheduleProcessing();
                }
            }
        }

        if (a_event->newContainer != 0 || a_event->oldContainer == 0) {
            return RE::BSEventNotifyControl::kContinue;
        }

        auto* manager = FollowerManager::GetSingleton();
        if (!manager->IsFollower(a_event->oldContainer)) return RE::BSEventNotifyControl::kContinue;
        auto* follower = RE::TESForm::LookupByID<RE::Actor>(a_event->oldContainer);
        if (!follower || follower->IsDead() || !follower->IsInCombat()) return RE::BSEventNotifyControl::kContinue;

        const auto count = std::abs(a_event->itemCount);
        if (count <= 0 || !a_event->reference) return RE::BSEventNotifyControl::kContinue;

        DroppedItemRecovery::GetSingleton()->RecordDrop(
            a_event->oldContainer, a_event->baseObj, count, a_event->reference);
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*)
    {
        if (!a_event || !a_event->equipped || !a_event->actor) return RE::BSEventNotifyControl::kContinue;
        auto* actor = a_event->actor->As<RE::Actor>();
        if (!actor || actor->IsPlayerRef()) return RE::BSEventNotifyControl::kContinue;

        auto* manager = FollowerManager::GetSingleton();
        if (!manager->IsFollower(actor->GetFormID())) return RE::BSEventNotifyControl::kContinue;
        if (manager->WasOwnEquipRecent(actor->GetFormID())) return RE::BSEventNotifyControl::kContinue;

        auto* form = RE::TESForm::LookupByID(a_event->baseObject);
        if (!form || !form->As<RE::TESObjectWEAP>()) return RE::BSEventNotifyControl::kContinue;

        // Savaş AI'sı atanmamış bir silah seçtiyse düzelt. Olay içinde ekipman değiştirilmez: görev kuyruğu.
        if (actor->IsInCombat()) {
            if (auto* tasks = SKSE::GetTaskInterface()) {
                const auto fid = actor->GetFormID();
                tasks->AddTask([fid]() {
                    auto* a = RE::TESForm::LookupByID<RE::Actor>(fid);
                    if (a) FollowerManager::GetSingleton()->EnforceCombatWeapons(a);
                });
            }
        }
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESHitEvent* a_event, RE::BSTEventSource<RE::TESHitEvent>*)
    {
        if (!a_event) return RE::BSEventNotifyControl::kContinue;

        auto target = a_event->target ? a_event->target->As<RE::Actor>() : nullptr;
        auto cause = a_event->cause ? a_event->cause->As<RE::Actor>() : nullptr;
        CombatTracker::GetSingleton()->NotifyCombatActivity(cause, target);

        // Simple Follower Framework - Dost Ateşi (Friendly Fire) Koruması
        // Oyuncunun takipçilere kazara vurması takipçilerin düşmanlaşmasını veya misilleme yapmasını engeller
        if (target && cause && cause->IsPlayerRef()) {
            if (Settings::GetSingleton()->frameworkFriendlyFire) {
                if (FollowerManager::GetSingleton()->IsFollower(target->GetFormID())) {
                    target->StopCombat();
                }
            }
        }

        // TESHitEvent sırasında oyun motoru hasar/zırh/ekipman hesaplamalarının ortasındadır.
        // Burada doğrudan DrinkPotion/RemoveItem çağırmak, FollowerEquipControl gibi harici
        // modların ekipman kancalarıyla (hooks) çakışarak STACK_OVERFLOW çökmesine yol açabilir.
        // Savaş iksirleri zaten TESCombatEvent ve saniyelik güvenli arka plan döngüsünde taranır.
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESWaitStopEvent* a_event, RE::BSTEventSource<RE::TESWaitStopEvent>*)
    {
        if (!a_event) return RE::BSEventNotifyControl::kContinue;

        // Oyuncu bekledi:
        // - Zamanı tick'le (ihtiyaçları azalt)
        // - Takipçiler hemen yememeli: 5 saniye bekleme süresi başlat
        ConsumableAI::GetSingleton()->NotifyWaitEnded();
        FollowerManager::GetSingleton()->UpdateGameTimeNeeds();
        NotifyKingCoreFollowersRested(KingCore::RestEventType::Wait);
        logger::info("TESWaitStopEvent: follower needs updated and wait delay started.");
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESSleepStopEvent* a_event, RE::BSTEventSource<RE::TESSleepStopEvent>*)
    {
        if (!a_event) return RE::BSEventNotifyControl::kContinue;

        // Oyuncu uyudu:
        // - Zamanı tick'le
        // - Takipçilerin yorgunluğunu %100 yap
        // - Takipçiler hemen yememeli: 5 saniye bekleme süresi başlat
        ConsumableAI::GetSingleton()->NotifySleepEnded();
        FollowerManager::GetSingleton()->OnSleepStop();
        NotifyKingCoreFollowersRested(KingCore::RestEventType::Sleep);
        logger::info("TESSleepStopEvent: follower needs updated, sleep delay started and sleep restored.");
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESFastTravelEndEvent* a_event, RE::BSTEventSource<RE::TESFastTravelEndEvent>*)
    {
        if (!a_event) return RE::BSEventNotifyControl::kContinue;

        // Hızlı seyahat tamamlandı — geçen zamanı hesapla ve ihtiyaçları güncelle
        ConsumableAI::GetSingleton()->NotifyWaitEnded();
        auto* fm = FollowerManager::GetSingleton();
        fm->UpdateGameTimeNeeds();

        // Hızlı seyahat sonrası tüm aktif takipçileri oyuncunun yanına getir (yalnızca otomatik ışınlanma açıksa)
        if (Settings::GetSingleton()->enableFollowerTeleport) {
            if (auto* tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([]() {
                    auto* player = RE::PlayerCharacter::GetSingleton();
                    if (!player) return;
                    auto* fm = FollowerManager::GetSingleton();
                    auto followers = fm->GetActiveFollowers();
                    for (auto* follower : followers) {
                        if (follower && !follower->IsDead()) {
                            fm->TeleportFollowerToPlayer(follower->GetFormID());
                        }
                    }
                });
            }
        }

        logger::info("TESFastTravelEndEvent: follower needs updated after journey.");
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESCellFullyLoadedEvent* a_event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*)
    {
        if (!a_event) return RE::BSEventNotifyControl::kContinue;

        // Hücre yüklendiğinde / alan değiştirildiğinde zamanı güncelle
        auto* fm = FollowerManager::GetSingleton();
        fm->UpdateGameTimeNeeds();

        // Otomatik ışınlanma kapalıysa hiçbir şey yapma
        if (!Settings::GetSingleton()->enableFollowerTeleport) {
            return RE::BSEventNotifyControl::kContinue;
        }

        // Hücre geçişi (yükleme kapısı, zindan girişi, şehir kapısı vb.) sonrası
        // eski dünyada veya iç/dış mekan geçişinde kalan takipçileri oyuncunun yanına taşı.
        // NOT: Aynı açık dünyada (ör. Tamriel'de at sürerken) bir dış hücreden diğerine geçişte ışınlama YAPMA!
        if (auto* tasks = SKSE::GetTaskInterface()) {
            tasks->AddTask([]() {
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (!player) return;
                auto* cell = player->GetParentCell();
                if (!cell) return;
                auto* playerWorld = player->GetWorldspace();
                const bool playerIsInterior = cell->IsInteriorCell();

                auto* fm = FollowerManager::GetSingleton();
                auto followers = fm->GetActiveFollowers();
                for (auto* follower : followers) {
                    if (!follower || follower->IsDead()) continue;
                    auto* fCell = follower->GetParentCell();
                    if (!fCell || fCell == cell) continue;

                    const bool followerIsInterior = fCell->IsInteriorCell();
                    auto* followerWorld = follower->GetWorldspace();

                    // Yalnızca iç/dış mekan geçişi veya worldspace değişimi varsa (kapı/ışınlanma) taşı
                    const bool crossedBoundary = (playerIsInterior != followerIsInterior) ||
                                                 (playerIsInterior && followerIsInterior) ||
                                                 (playerWorld != followerWorld);
                    if (crossedBoundary) {
                        fm->TeleportFollowerToPlayer(follower->GetFormID());
                    }
                }
            });
        }

        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const RE::TESDeathEvent* a_event, RE::BSTEventSource<RE::TESDeathEvent>*)
    {
        if (!a_event || !a_event->actorDying) return RE::BSEventNotifyControl::kContinue;

        auto actor = a_event->actorDying->As<RE::Actor>();
        if (!actor || actor->IsPlayerRef()) return RE::BSEventNotifyControl::kContinue;

        CombatTracker::GetSingleton()->NotifyDeath(actor);

        RE::FormID formID = actor->GetFormID();
        auto manager = FollowerManager::GetSingleton();
        if (manager->IsFollower(formID)) {
            logger::info("TESDeathEvent: Follower {} [{:08X}] died — unregistering from system.",
                actor->GetName(), formID);
            manager->UnregisterFollower(formID);
        }

        return RE::BSEventNotifyControl::kContinue;
    }


    namespace
    {
        std::atomic<bool> s_ostimInstalledChecked{ false };
        std::atomic<bool> s_ostimInstalled{ false };
        std::atomic<bool> s_ostimActive{ false };
        std::atomic<int64_t> s_ostimCooldownUntilMs{ 0 };

        int64_t NowSteadyMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        }
    }

    bool EventManager::IsOstimInstalled()
    {
        if (!s_ostimInstalledChecked.load(std::memory_order_relaxed)) {
            auto* dataHandler = RE::TESDataHandler::GetSingleton();
            if (dataHandler) {
                bool found = dataHandler->LookupModByName("OStim.esp") != nullptr ||
                             dataHandler->LookupLoadedLightModByName("OStim.esp") != nullptr ||
                             dataHandler->LookupModByName("OStim.esm") != nullptr ||
                             dataHandler->LookupModByName("OStimStandalone.esp") != nullptr;
                s_ostimInstalled.store(found, std::memory_order_relaxed);
                s_ostimInstalledChecked.store(true, std::memory_order_relaxed);
                if (found) {
                    logger::info("EventManager: OStim detected in load order. Scene protection and 15s cooldown enabled.");
                }
            }
        }
        return s_ostimInstalled.load(std::memory_order_relaxed);
    }

    bool EventManager::IsOstimActive()
    {
        if (!IsOstimInstalled()) return false;
        return s_ostimActive.load(std::memory_order_relaxed);
    }

    bool EventManager::IsOstimBusy()
    {
        if (!IsOstimInstalled()) return false;
        if (s_ostimActive.load(std::memory_order_relaxed)) return true;
        return NowSteadyMs() < s_ostimCooldownUntilMs.load(std::memory_order_relaxed);
    }

    RE::BSEventNotifyControl EventManager::ProcessEvent(const SKSE::ModCallbackEvent* a_event, RE::BSTEventSource<SKSE::ModCallbackEvent>*)
    {
        if (!a_event) return RE::BSEventNotifyControl::kContinue;

        std::string_view name = a_event->eventName.c_str();
        if (name == "ostim_start" || name == "ostim_thread_start" || name == "ostim_scene_start") {
            s_ostimInstalled.store(true, std::memory_order_relaxed);
            s_ostimInstalledChecked.store(true, std::memory_order_relaxed);
            s_ostimActive.store(true, std::memory_order_relaxed);
            logger::info("EventManager: OStim scene started (event: {}). Suspending ALL follower actions.", name);
        } else if (name == "ostim_end" || name == "ostim_thread_end" || name == "ostim_scene_end") {
            s_ostimActive.store(false, std::memory_order_relaxed);
            const int64_t resumeAt = NowSteadyMs() + 15000;
            s_ostimCooldownUntilMs.store(resumeAt, std::memory_order_relaxed);
            logger::info("EventManager: OStim scene ended (event: {}). Follower actions suspended for 15s cooldown.", name);
        }

        return RE::BSEventNotifyControl::kContinue;
    }
}
