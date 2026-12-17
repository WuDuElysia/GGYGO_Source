/**
 * @file GGYGOSquadView.cpp
 * @brief 按本地玩家和实际槽实例读取队伍与 GAS 属性，保存下一次进场使用的预设。
 */
#include "Teams/UI/GGYGOSquadView.h"

#include "AbilitySystem/Attributes/GGYGOHealthSet.h"
#include "AbilitySystem/GGYGOAbilitySystemLog.h"
#include "Character/Data/GGYGOPawnData.h"
#include "Character/GGYGOCharacterBase.h"
#include "Input/GGYGOPlayerInput.h"
#include "Player/GGYGOLocalPlayer.h"
#include "Player/GGYGOPlayerController.h"
#include "Player/GGYGOPlayerState.h"
#include "Teams/GGYGOCharacterSlot.h"
#include "Teams/GGYGOSquadComponent.h"
#include "Teams/GGYGOSquadPresets.h"
#include "Teams/GGYGOSquadTypes.h"
#include "AbilitySystemComponent.h"
#include "Engine/AssetManager.h"
#include "Engine/GameInstance.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "EnhancedInputSubsystems.h"
#include "UserSettings/EnhancedInputUserSettings.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(GGYGOSquadView)

void UGGYGOSquadView::NativeConstruct()
{
	Super::NativeConstruct();
	if (APlayerController* PC = GetOwningPlayer())
	{
		PC->OnPossessedPawnChanged.AddUniqueDynamic(this, &ThisClass::HandlePawn);
		InputSubsystem = ULocalPlayer::GetSubsystem<UEnhancedInputLocalPlayerSubsystem>(PC->GetLocalPlayer());
		if (InputSubsystem.IsValid())
		{
			InputSubsystem->ControlMappingsRebuiltDelegate.AddUniqueDynamic(this, &ThisClass::RefreshSquad);
		}
		ObserveSquad();
	}
}

void UGGYGOSquadView::NativeDestruct()
{
	EndDraft();
	ReleaseSquad();
	if (APlayerController* PC = GetOwningPlayer())
	{
		PC->OnPossessedPawnChanged.RemoveDynamic(this, &ThisClass::HandlePawn);
	}
	if (InputSubsystem.IsValid())
	{
		InputSubsystem->ControlMappingsRebuiltDelegate.RemoveDynamic(this, &ThisClass::RefreshSquad);
	}
	InputSubsystem.Reset();
	Super::NativeDestruct();
}

void UGGYGOSquadView::ObserveSquad()
{
	ReleaseSquad();
	const APlayerController* PC = GetOwningPlayer();
	const auto* PS = PC ? PC->GetPlayerState<AGGYGOPlayerState>() : nullptr;
	ObservedSquad = PS ? PS->GetSquadComponent() : nullptr;
	if (ObservedSquad.IsValid())
	{
		ObservedSquad->OnSlotsChanged.AddUObject(this, &ThisClass::ObserveSlots);
		ObservedSquad->OnActiveCharacterChanged.AddDynamic(this, &ThisClass::HandleActive);
	}
	ObserveSlots();
}

void UGGYGOSquadView::ReleaseSquad()
{
	if (ObservedSquad.IsValid())
	{
		ObservedSquad->OnSlotsChanged.RemoveAll(this);
		ObservedSquad->OnActiveCharacterChanged.RemoveDynamic(this, &ThisClass::HandleActive);
	}
	ObservedSquad.Reset();
	for (const auto& Entry : ObservedSlots)
	{
		if (AGGYGOCharacterSlot* MemberSlot = Entry.Get())
		{
			MemberSlot->OnPawnDataReceived.RemoveAll(this);
			UAbilitySystemComponent* ASC = MemberSlot->GetAbilitySystemComponent();
			ASC->GetGameplayAttributeValueChangeDelegate(UGGYGOHealthSet::GetHealthAttribute()).RemoveAll(this);
			ASC->GetGameplayAttributeValueChangeDelegate(UGGYGOHealthSet::GetMaxHealthAttribute()).RemoveAll(this);
		}
	}
	ObservedSlots.Reset();
}

void UGGYGOSquadView::ObserveSlots()
{
	// 登记只追加，清空时整队一起退役。迟到的槽可能填在先到的槽之前。
	UGGYGOSquadComponent* Squad = ObservedSquad.Get();
	if (Squad)
	{
		for (int32 Index = 0; Index < Squad->GetSlotCount(); ++Index)
		{
			AGGYGOCharacterSlot* MemberSlot = Squad->GetSlot(Index);
			if (!IsValid(MemberSlot) || ObservedSlots.Contains(MemberSlot)) { continue; }
			ObservedSlots.Add(MemberSlot);
			MemberSlot->OnPawnDataReceived.AddUObject(this, &ThisClass::RefreshSquad);
			UAbilitySystemComponent* ASC = MemberSlot->GetAbilitySystemComponent();
			ASC->GetGameplayAttributeValueChangeDelegate(UGGYGOHealthSet::GetHealthAttribute())
				.AddUObject(this, &ThisClass::HandleAttribute);
			ASC->GetGameplayAttributeValueChangeDelegate(UGGYGOHealthSet::GetMaxHealthAttribute())
				.AddUObject(this, &ThisClass::HandleAttribute);
		}
	}
	RefreshSquad();
}

void UGGYGOSquadView::HandleAttribute(const FOnAttributeChangeData&) { RefreshSquad(); }
void UGGYGOSquadView::HandleActive(AGGYGOCharacterBase*) { RefreshSquad(); }
void UGGYGOSquadView::HandlePawn(APawn*, APawn*) { RefreshSquad(); }
void UGGYGOSquadView::RefreshSquad() { OnSquadChanged(); }

FText UGGYGOSquadView::MemberLabel(const FPrimaryAssetId& Member) const
{
	for (const auto& Choice : Choices)
	{
		if (Choice.Member == Member) { return Choice.DisplayName; }
	}
	return FText::FromName(Member.PrimaryAssetName);
}

FText UGGYGOSquadView::GetEditorKey() const
{
	const auto* PC = GetOwningPlayer<AGGYGOPlayerController>();
	return PC ? PC->GetSquadKeyLabel(INDEX_NONE) : FText::GetEmpty();
}

bool UGGYGOSquadView::ReadSlot(int32 Index, FText& MemberName, FText& KeyLabel, float& Health,
	float& MaxHealth, float& Fraction, bool& Active) const
{
	const auto* PC = GetOwningPlayer<AGGYGOPlayerController>();
	const auto* Squad = ObservedSquad.Get();
	const AGGYGOCharacterSlot* MemberSlot = Squad ? Squad->GetSlot(Index) : nullptr;
	if (!PC || !IsValid(MemberSlot) || !MemberSlot->GetPawnData()) { return false; }
	const auto* Set = MemberSlot->GetAbilitySystemComponent()->GetSet<UGGYGOHealthSet>();
	if (!Set) { return false; }
	MemberName = MemberLabel(MemberSlot->GetPawnData()->GetPrimaryAssetId());
	KeyLabel = PC->GetSquadKeyLabel(Index);
	Health = Set->GetHealth();
	MaxHealth = Set->GetMaxHealth();
	Fraction = MaxHealth > 0.0f ? Health / MaxHealth : 0.0f;
	Active = MemberSlot == Squad->GetActiveSlot() && PC->GetPawn() && PC->GetPawn() == MemberSlot->GetAvatarPawn();
	return true;
}

bool UGGYGOSquadView::BeginDraft()
{
	auto* PC = GetOwningPlayer<AGGYGOPlayerController>();
	auto* LP = GetOwningLocalPlayer<UGGYGOLocalPlayer>();
	auto* Input = PC ? Cast<UGGYGOPlayerInput>(PC->PlayerInput) : nullptr;
	if (bEditing || !LP || !Input || LP->IsInputMappingRemovalStarted() || !IsFocusable()) { return false; }

	if (PC->HasAuthority() && LP->GetGameInstance()->GetFirstGamePlayer() == LP)
	{
		UGGYGOSquadPresets* Presets = LP->GetSquadPresets();
		if (Presets)
		{
			EditingPresets = Presets;
			OriginalPreset = Presets->GetActivePresetIndex();
			if (const auto* Preset = Presets->GetActivePreset())
			{
				OriginalMembers = Preset->Members;
				for (const auto& Member : OriginalMembers)
				{
					if (Member != FPrimaryAssetId()) { Draft.Add(Member); }
				}
			}
		}
	}
	if (Draft.IsEmpty() && ObservedSquad.IsValid())
	{
		for (int32 Index = 0; Index < ObservedSquad->GetSlotCount(); ++Index)
		{
			const auto* MemberSlot = ObservedSquad->GetSlot(Index);
			if (MemberSlot && MemberSlot->GetPawnData()) { Draft.Add(MemberSlot->GetPawnData()->GetPrimaryAssetId()); }
		}
	}
	Selected = FMath::Min(Draft.Num(), GGYGO_MAX_SQUAD_SIZE - 1);
	OriginalInput = Input;
	bEditing = true;
	const TSharedRef<SWidget> Root = TakeWidget();
	if (InputSubsystem.IsValid() && InputSubsystem->GetUserSettings())
	{
		Input->BeginKeyBindingMenuObservation(*InputSubsystem->GetUserSettings(), Root);
	}
	FInputModeUIOnly Mode;
	Mode.SetWidgetToFocus(Root);
	PC->SetInputMode(Mode);
	PC->SetShowMouseCursor(true);
	return true;
}

void UGGYGOSquadView::EndDraft()
{
	if (!bEditing) { return; }
	bEditing = false;
	EditingPresets.Reset();
	OriginalPreset = INDEX_NONE;
	OriginalMembers.Reset();
	Draft.Reset();
	APlayerController* PC = GetOwningPlayer();
	const auto* LP = GetOwningLocalPlayer<UGGYGOLocalPlayer>();
	UGGYGOPlayerInput* Input = OriginalInput.Get();
	OriginalInput.Reset();
	if (!Input || !PC || PC->PlayerInput != Input || !LP || LP->PlayerController != PC
		|| PC->GetLocalPlayer() != LP || !PC->GetWorld() || !LP->ViewportClient || LP->ViewportClient != PC->GetWorld()->GetGameViewport()) { return; }
	const TSharedPtr<SWidget> Root = GetCachedWidget();
	// 原控制器退役时仍应清除共享视口的 IgnoreInput，但不能重建正在移除的映射。
	if (Root && !LP->IsInputMappingRemovalStarted() && !PC->IsActorBeingDestroyed()
		&& InputSubsystem.IsValid() && InputSubsystem->GetUserSettings())
	{
		Input->BeginKeyBindingMenuClose(*InputSubsystem->GetUserSettings(), *Root);
	}
	PC->SetInputMode(FInputModeGameOnly());
	PC->SetShowMouseCursor(false);
}

FReply UGGYGOSquadView::NativeOnPreviewKeyDown(const FGeometry& Geometry, const FKeyEvent& Event)
{
	if (bEditing && Event.GetKey() == EKeys::Escape)
	{
		OnCancelRequested();
		return FReply::Handled();
	}
	return Super::NativeOnPreviewKeyDown(Geometry, Event);
}

bool UGGYGOSquadView::CanEditDraft() const
{
	const APlayerController* PC = GetOwningPlayer();
	return bEditing && EditingPresets.IsValid() && PC && PC->HasAuthority()
		&& PC->PlayerInput == OriginalInput.Get() && OriginalInput.IsValid()
		&& GGYGOSquad::IsMemberCountWithinCapacity(OriginalMembers.Num());
}

bool UGGYGOSquadView::ReadDraft(int32 Index, FText& MemberName) const
{
	MemberName = Draft.IsValidIndex(Index) ? MemberLabel(Draft[Index]) : FText::GetEmpty();
	return Selected == Index;
}

bool UGGYGOSquadView::IsAvailable(const FPrimaryAssetId& Member) const
{
	const UAssetManager* Manager = UAssetManager::GetIfInitialized();
	return Manager && Member.PrimaryAssetType == UGGYGOPawnData::StaticClass()->GetFName()
		&& Choices.ContainsByPredicate([&Member](const auto& Item) { return Item.Member == Member && !Item.DisplayName.IsEmpty(); })
		&& Manager->GetPrimaryAssetPath(Member).IsValid();
}

bool UGGYGOSquadView::ReadChoice(int32 Index, FText& MemberName) const
{
	if (!Choices.IsValidIndex(Index) || !IsAvailable(Choices[Index].Member)) { return false; }
	MemberName = Choices[Index].DisplayName;
	return true;
}

void UGGYGOSquadView::SelectSlot(int32 Index)
{
	if (CanEditDraft() && Index >= 0 && Index < GGYGO_MAX_SQUAD_SIZE) { Selected = FMath::Min(Index, Draft.Num()); }
}

void UGGYGOSquadView::PlaceMember(int32 ChoiceIndex)
{
	if (!CanEditDraft() || !Choices.IsValidIndex(ChoiceIndex) || !IsAvailable(Choices[ChoiceIndex].Member)) { return; }
	const auto& Member = Choices[ChoiceIndex].Member;
	if (Selected == Draft.Num()) { Draft.Add(Member); }
	else { Draft[Selected] = Member; }
	Selected = FMath::Min(Selected + 1, GGYGO_MAX_SQUAD_SIZE - 1);
}

void UGGYGOSquadView::MoveMember(int32 Direction)
{
	const int32 Target = Selected + Direction;
	if (CanEditDraft() && Draft.IsValidIndex(Selected) && Draft.IsValidIndex(Target))
	{
		Draft.Swap(Selected, Target);
		Selected = Target;
	}
}

void UGGYGOSquadView::RemoveMember()
{
	if (CanEditDraft() && Draft.IsValidIndex(Selected)) { Draft.RemoveAt(Selected); }
}

bool UGGYGOSquadView::SaveDraft()
{
	auto* LP = GetOwningLocalPlayer<UGGYGOLocalPlayer>();
	if (!CanEditDraft() || Draft.IsEmpty() || !LP || LP->IsInputMappingRemovalStarted()
		|| LP->GetSquadPresets() != EditingPresets.Get()) { return false; }
	UGGYGOSquadPresets* Presets = EditingPresets.Get();
	if (!Presets || Presets->IsSaveInProgress() || Presets->GetActivePresetIndex() != OriginalPreset
		|| (Presets->GetActivePreset() && Presets->GetActivePreset()->Members != OriginalMembers)) { return false; }
	for (const auto& Member : Draft)
	{
		if (!IsAvailable(Member))
		{
			UE_LOG(LogGGYGOAbilitySystem, Warning, TEXT("[Teams] 不可用的编队成员 %s，原预设保留。"), *Member.ToString());
			return false;
		}
	}

	const bool bNew = OriginalPreset == INDEX_NONE;
	const int32 Index = bNew ? Presets->AddPreset(NSLOCTEXT("Squad", "Default", "出战队伍").ToString()) : OriginalPreset;
	if (Presets->SetPresetMembers(Index, Draft) && Presets->SaveGameToSlotForLocalPlayer()
		&& Presets->WasLastSaveSuccessful())
	{
		OriginalPreset = Index;
		OriginalMembers = Draft;
		return true;
	}
	if (bNew) { Presets->RemovePreset(Index); }
	else { Presets->SetPresetMembers(Index, OriginalMembers); }
	return false;
}

void UGGYGOSquadView::OpenInputSettings()
{
	if (auto* PC = GetOwningPlayer<AGGYGOPlayerController>()) { PC->OpenKeySettings(); }
}
