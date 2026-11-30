/** @file GGYGOAuthoredActionAbility.cpp @brief GAS 原激活消费 Animation 窗口，由 Combat 查询命中。 */
#include "AbilitySystem/Abilities/GGYGOAuthoredActionAbility.h"
#include "AbilitySystem/Tasks/GGYGOAbilityTask_PlayMontageAndWaitForEvent.h"
#include "AbilitySystem/GGYGOAbilitySystemLog.h"
#include "Combat/HitDetection/GGYGOCombatHitQuery.h"
#include "AbilitySystemBlueprintLibrary.h"
#include "AbilitySystemComponent.h"
#include "Animation/AnimMontage.h"
#include "GameplayEffect.h"
#include "System/GGYGOGameplayTags.h"

void UGGYGOAuthoredActionAbility::ActivateAbilityBody(const FGGYGOAbilityActivationHandle& Original,
	FGameplayAbilitySpecHandle Handle, const FGameplayAbilityActorInfo* ActorInfo, FGameplayAbilityActivationInfo Info,
	const FGameplayEventData* TriggerEventData)
{
	UAbilitySystemComponent* ASC = GetAbilitySystemComponentFromActorInfo();
	FGameplayEffectQuery Condition;
	Condition.EffectDefinition = VariantCondition;
	bVariantChain = ASC && VariantCondition && !ASC->GetActiveEffects(Condition).IsEmpty();
	bCanChain = false;
	NextIndex = 0;
	if (!ASC)
	{
		RequestAbilityEnd(Original, true, true);
		return;
	}
	if (IsActivationCurrent(Original)) { PlayStage(Original, bVariantChain ? Variant : Action, true); }
}

void UGGYGOAuthoredActionAbility::InputPressed(FGameplayAbilitySpecHandle Handle,
	const FGameplayAbilityActorInfo* ActorInfo, FGameplayAbilityActivationInfo Info)
{
	Super::InputPressed(Handle, ActorInfo, Info);
	const auto Original = CaptureCurrentActivation();
	if (!IsActivationCurrent(Original) || !bBufferOpen) { return; }
	if (bCanChain) { AdvanceStage(Original); }
	else { bPressedInBuffer = true; }
}

void UGGYGOAuthoredActionAbility::AdvanceStage(const FGGYGOAbilityActivationHandle& Original)
{
	const auto& Remaining = bVariantChain ? VariantFollowups : Followups;
	if (!IsActivationCurrent(Original) || !bCanChain || !StageTask.IsValid() || !Remaining.IsValidIndex(NextIndex)) { return; }
	bCanChain = false;
	bBufferOpen = false;
	bPressedInBuffer = false;
	StageTask->EndTask();
	StageTask.Reset();
	PlayStage(Original, Remaining[NextIndex++], false);
}

void UGGYGOAuthoredActionAbility::CleanupAbilityResourcesForTermination(const FGGYGOAbilityTerminationContext& Context)
{
	StageTask.Reset();
	bCanChain = false;
	bBufferOpen = false;
	bPressedInBuffer = false;
	Super::CleanupAbilityResourcesForTermination(Context);
}

void UGGYGOAuthoredActionAbility::PlayStage(const FGGYGOAbilityActivationHandle& Original, const FGGYGOAuthoredAction& Selection, bool bFirstStage)
{
	const auto Reject = [this, Original](const FString& Error)
	{
		UE_LOG(LogGGYGOAbilitySystem, Error, TEXT("动作能力 %s 拒绝：%s"), *GetName(), *Error);
		RequestAbilityEnd(Original, true, true);
	};
	if (!IsValid(Selection.Montage) || !FinishWindow.IsValid())
	{
		Reject(TEXT("缺少 ASC、动作或收尾窗"));
		return;
	}
	FGameplayTagContainer Tags(FinishWindow);
	Tags.AddTag(GGYGOGameplayTags::Event_Montage_ComboWindowBegin);
	Tags.AddTag(GGYGOGameplayTags::Event_Montage_ComboWindow);
	if (ImpactWindow.IsValid()) { Tags.AddTag(ImpactWindow); }
	if (StateChangeWindow.IsValid()) { Tags.AddTag(StateChangeWindow); }
	TArray<FGGYGOMontageWindowDeclaration> Declarations;
	FString Error;
	using FTask = UGGYGOAbilityTask_PlayMontageAndWaitForEvent;
	if (!FTask::ResolveOriginalMontageWindows(Selection.Montage, Tags, 0, Selection.Montage->GetPlayLength(), Declarations, Error))
	{
		Reject(Error);
		return;
	}
	const bool bHasFinish = Declarations.ContainsByPredicate([this](const auto& D) { return D.BeginEventTag == FinishWindow; });
	const bool bHasImpact = Declarations.ContainsByPredicate([this](const auto& D) { return D.BeginEventTag == ImpactWindow; });
	const bool bChangesState = Selection.AddStateEffect || Selection.RemoveStateEffect;
	const bool bHasStateWindow = Declarations.ContainsByPredicate([this](const auto& D) { return D.BeginEventTag == StateChangeWindow; });
	if (!bHasFinish || bChangesState != bHasStateWindow || (Selection.EffectOnTarget && !bHasImpact))
	{
		Reject(TEXT("动作的收尾、状态或伤害窗口不完整"));
		return;
	}
	for (const auto& Declaration : Declarations)
	{
		if (Declaration.BeginEventTag != ImpactWindow) { continue; }
		const auto* Impact = Cast<UGGYGOAnimNotifyState_ActionImpact>(Declaration.GetSourceNotify());
		const FVector HalfSize = Impact ? Impact->HalfSize : Selection.HitHalfSize;
		const float Multiplier = Impact ? Impact->Multiplier : Selection.AttackMultiplier;
		if (!TargetClass || HalfSize.ContainsNaN() || HalfSize.GetMin() <= 0.f ||
			(Selection.EffectOnTarget && (!FMath::IsFinite(Multiplier) || Multiplier <= 0.f)))
		{
			Reject(TEXT("命中窗缺少有效范围、目标或伤害倍率"));
			return;
		}
	}
	FTask* Task = FTask::PlayMontageAndWaitForEvent(this, NAME_None, Selection.Montage, Tags);
	if (!Task || !Task->ConfigureOriginalMontageWindows(Declarations, Error))
	{
		Reject(Error);
		return;
	}
	FTask::FNativeCallbacks Callbacks;
	const TWeakObjectPtr<FTask> WeakTask(Task);
	Callbacks.WindowReceived.BindWeakLambda(this, [this, WeakTask, Original, Selection](const FGGYGOMontageWindowFact& Fact)
	{
		if (WeakTask.IsValid() && WeakTask->IsOriginalMontageWindowFact(Fact) && IsActivationCurrent(Original))
		{
			ReceiveWindow(Original, Selection, Fact);
		}
	});
	const auto Terminate = [this, Original](FGameplayTag, FGameplayEventData) { RequestAbilityEnd(Original, true, true); };
	Callbacks.OnInterrupted.BindWeakLambda(this, Terminate);
	Callbacks.OnCancelled.BindWeakLambda(this, Terminate);
	// 收尾依赖作者窗，缺失时自然播完也不能补发命中或状态变化。
	Callbacks.OnCompleted.BindWeakLambda(this, Terminate);
	Callbacks.OnFailed.BindWeakLambda(this, [Reject](const FGGYGOMontageTaskFailureFact&){ Reject(TEXT("Montage 播放失败")); });
	if (!Task->RegisterNativeCallbacks(MoveTemp(Callbacks)).IsValid() ||
		(bFirstStage && !CommitAbility(GetCurrentAbilitySpecHandle(), GetCurrentActorInfo(), GetCurrentActivationInfo())))
	{
		Reject(TEXT("注册或提交失败"));
		return;
	}
	if (IsActivationCurrent(Original))
	{
		StageTask = Task;
		Task->ReadyForActivation();
	}
}

void UGGYGOAuthoredActionAbility::ReceiveWindow(const FGGYGOAbilityActivationHandle& Original,
	const FGGYGOAuthoredAction& Selection, const FGGYGOMontageWindowFact& Fact)
{
	if (Fact.Declaration.BeginEventTag == GGYGOGameplayTags::Event_Montage_ComboWindow)
	{
		bBufferOpen = Fact.Phase == EGGYGOMontageWindowPhase::Begin;
		if (!bBufferOpen) { bPressedInBuffer = false; }
		return;
	}
	if (Fact.Declaration.BeginEventTag == GGYGOGameplayTags::Event_Montage_ComboWindowBegin)
	{
		bCanChain = Fact.Phase == EGGYGOMontageWindowPhase::Begin;
		if (bCanChain && bPressedInBuffer) { AdvanceStage(Original); }
		return;
	}
	if (Fact.Phase != EGGYGOMontageWindowPhase::Begin) { return; }
	AActor* Avatar = GetAvatarActorFromActorInfo();
	UAbilitySystemComponent* ASC = GetAbilitySystemComponentFromActorInfo();
	if (!IsValid(Avatar) || !IsValid(ASC)) { return; }
	if (Fact.Declaration.BeginEventTag == FinishWindow)
	{
		RequestAbilityEnd(Original, true, false);
		return;
	}
	if (Fact.Declaration.BeginEventTag == StateChangeWindow)
	{
		if (!Avatar->HasAuthority()) { return; }
		if (Selection.RemoveStateEffect)
		{
			FGameplayEffectQuery Query;
			Query.EffectDefinition = Selection.RemoveStateEffect;
			ASC->RemoveActiveEffects(Query);
		}
		if (IsActivationCurrent(Original) && IsValid(ASC) && Selection.AddStateEffect)
		{
			const FGameplayEffectSpecHandle Spec = MakeOutgoingGameplayEffectSpec(Selection.AddStateEffect, GetAbilityLevel());
			if (!Spec.IsValid() || !ASC->ApplyGameplayEffectSpecToSelf(*Spec.Data).WasSuccessfullyApplied())
			{
				UE_LOG(LogGGYGOAbilitySystem, Error, TEXT("状态效果未应用：%s"), *Selection.Montage->GetName());
				RequestAbilityEnd(Original, true, true);
			}
		}
		return;
	}
	if (!Avatar->HasAuthority() || Fact.Declaration.BeginEventTag != ImpactWindow) { return; }
	FString Error;
	const auto Query = FGGYGOCombatHitQuery::Open(Avatar, Error);
	TArray<FGGYGOCombatOverlapFact> Hits;
	const auto* Impact = Cast<UGGYGOAnimNotifyState_ActionImpact>(Fact.Declaration.GetSourceNotify());
	const FVector Offset = Impact ? Impact->Offset : Selection.HitOffset;
	const FVector HalfSize = Impact ? Impact->HalfSize : Selection.HitHalfSize;
	const FTransform Basis = Avatar->GetActorTransform();
	if (!Query || !Query->OverlapBox(Basis.TransformPositionNoScale(Offset), Basis.GetRotation(),
		HalfSize, ECC_Pawn, Hits, Error))
	{
		UE_LOG(LogGGYGOAbilitySystem, Error, TEXT("动作能力 %s 命中查询失败：%s"), *GetName(), *Error);
		RequestAbilityEnd(Original, true, true);
		return;
	}
	for (const auto& Hit : Hits)
	{
		if (!IsActivationCurrent(Original)) { return; }
		AActor* Target = Hit.Overlap.GetActor();
		if (!IsValid(Target) || !Target->IsA(TargetClass)) { continue; }
		auto* Receiver = UAbilitySystemBlueprintLibrary::GetAbilitySystemComponent(Target);
		if (!Receiver) { continue; }
		UE_LOG(LogGGYGOAbilitySystem, Display, TEXT("AuthoredAction.Hit %s -> %s via %s"), *Avatar->GetName(), *Target->GetName(), *Selection.Montage->GetName());
		if (Selection.EffectOnTarget)
		{
			const auto Spec = MakeOutgoingGameplayEffectSpec(Selection.EffectOnTarget, GetAbilityLevel());
			if (!Spec.IsValid())
			{
				UE_LOG(LogGGYGOAbilitySystem, Error, TEXT("伤害效果无效：%s"), *Selection.Montage->GetName());
				RequestAbilityEnd(Original, true, true);
				return;
			}
			Spec.Data->SetSetByCallerMagnitude(GGYGOGameplayTags::SetByCaller_DamageMultiplier, Impact ? Impact->Multiplier : Selection.AttackMultiplier);
			ASC->ApplyGameplayEffectSpecToTarget(*Spec.Data, Receiver);
		}
	}
}
