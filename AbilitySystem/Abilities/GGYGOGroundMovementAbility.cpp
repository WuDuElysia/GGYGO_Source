/** @file GGYGOGroundMovementAbility.cpp @brief 以原播放实例和 CMC 完成事实归还地面动作。 */
#include "AbilitySystem/Abilities/GGYGOGroundMovementAbility.h"
#include "AbilitySystem/Abilities/GGYGOMontageActionResources.h"
#include "AbilitySystem/GGYGOAbilitySystemLog.h"
#include "Animation/AnimMontage.h"
#include "GameFramework/Character.h"

bool UGGYGOGroundMovementAbility::CanActivateAbilityAdditional(FGameplayAbilitySpecHandle Handle,
	const FGameplayAbilityActorInfo* ActorInfo, const FGameplayTagContainer* SourceTags,
	const FGameplayTagContainer* TargetTags, FGameplayTagContainer* OptionalRelevantTags) const
{
	const auto* Movement = ActorInfo ? Cast<UGGYGOCharacterMovementComponent>(ActorInfo->MovementComponent.Get()) : nullptr;
	return Movement && Movement->IsMovingOnGround() && !Movement->HasActiveActionMotion()
		&& Super::CanActivateAbilityAdditional(Handle, ActorInfo, SourceTags, TargetTags, OptionalRelevantTags);
}

void UGGYGOGroundMovementAbility::RejectMovement(const FGGYGOAbilityActivationHandle& Original, const FString& Reason)
{
	if (!IsActivationCurrent(Original)) { return; }
	UE_LOG(LogGGYGOAbilitySystem, Error, TEXT("地面动作 %s 拒绝执行：%s"), *GetPathName(), *Reason);
	RequestAbilityEnd(Original, true, true);
}

void UGGYGOGroundMovementAbility::ActivateAbilityBody(const FGGYGOAbilityActivationHandle& Original,
	FGameplayAbilitySpecHandle Handle, const FGameplayAbilityActorInfo* ActorInfo,
	FGameplayAbilityActivationInfo ActivationInfo, const FGameplayEventData* TriggerEventData)
{
	using FTask = UGGYGOAbilityTask_PlayMontageAndWaitForEvent;
	const auto Playback = MakeShared<FGGYGOMontageActionResources>();
	Playback->Activation = Original;
	Playback->Movement = Cast<UGGYGOCharacterMovementComponent>(ActorInfo->MovementComponent.Get());
	Playback->TranslationScale = 1.f;
	Playback->AbilityPath = GetPathName();
	FString Error;
	if (!Playback->Movement.IsValid() || !GGYGOActionMotionSource::BuildSourceBinding(
		MovementMontage, MotionSlot, MotionSection, Playback->Source, Error))
	{
		RejectMovement(Original, Error.IsEmpty() ? TEXT("缺少角色移动组件") : Error);
		return;
	}
	ActivePlayback = Playback;
	bTransitionPointConsumed = false;
	if (!CommitAbility(Handle, ActorInfo, ActivationInfo))
	{
		RequestAbilityEnd(Original, true, true);
		return;
	}
	if (!IsActivationCurrent(Original)) { return; }
	FTask* Task = FTask::PlayMontageAndWaitForEvent(this, NAME_None, MovementMontage,
		FGameplayTagContainer(), 1.f, MotionSection, true, 0.f);
	if (!IsActivationCurrent(Original))
	{
		if (IsValid(Task)) { Task->TaskOwnerEnded(); }
		return;
	}
	if (!Playback->AdoptTask(Task))
	{
		RejectMovement(Original, TEXT("无法取得 Montage 任务"));
		return;
	}
	Playback->EffectiveRate = Task->GetEffectivePlayRate();
	const TWeakPtr<FGGYGOMontageActionResources> WeakPlayback = Playback;
	FTask::FNativeCallbacks Callbacks;
	if (!TransitionNotifyName.IsNone())
	{
		if (!Task->ConfigureOriginalMontageNotify(TransitionNotifyName, Error))
		{
			RejectMovement(Original, Error);
			return;
		}
		Callbacks.NotifyReceived.BindWeakLambda(this, [this, WeakPlayback, Original](const FGGYGOMontageNotifyFact& Fact)
		{
			const auto Source = WeakPlayback.Pin();
			if (!Source || Source != ActivePlayback || !IsActivationCurrent(Original) || bTransitionPointConsumed
				|| Fact.NotifyName != TransitionNotifyName || Fact.MontageInstanceId != Source->MontageInstanceId) { return; }
			bTransitionPointConsumed = true;
			if (!TryTakeGroundMovementTransition(Source->Movement.Get()) || !IsActivationCurrent(Original)) { return; }
			// 明确交回步态，必须终止原曲线，不能按自然完成继续消费剩余位移。
			Source->ReleaseMotion(EGGYGOActionMotionReleaseReason::Replaced);
			RequestAbilityEnd(Original, true, false);
		});
	}
	Callbacks.OnBlendOut.BindWeakLambda(this, [this, WeakPlayback, Original](FGameplayTag, FGameplayEventData)
	{
		const auto Source = WeakPlayback.Pin();
		FString Reason;
		if (Source && IsActivationCurrent(Original) && !Source->AcceptNaturalBlendOut(Reason)) { RejectMovement(Original, Reason); }
	});
	Callbacks.OnCompleted.BindWeakLambda(this, [this, WeakPlayback, Original](FGameplayTag, FGameplayEventData)
	{
		const auto Source = WeakPlayback.Pin();
		if (!Source || !IsActivationCurrent(Original)) { return; }
		FString Reason;
		if (!Source->AcceptMontageCompletion(Reason)) { RejectMovement(Original, Reason); return; }
		CompleteMovement(Source);
	});
	Callbacks.OnInterrupted.BindWeakLambda(this, [this, Original](FGameplayTag, FGameplayEventData)
	{
		RequestAbilityEnd(Original, true, true);
	});
	Callbacks.OnCancelled = Callbacks.OnInterrupted;
	Callbacks.OnInterruptedAfterNaturalBlendOut.BindWeakLambda(this, [this, Original]()
	{
		RequestAbilityEnd(Original, true, true);
	});
	Callbacks.bNotifyNativeOnOwnerCancellation = false;
	Callbacks.OnFailed.BindWeakLambda(this, [this, Original](const FGGYGOMontageTaskFailureFact& Fact)
	{
		RejectMovement(Original, Fact.Diagnostic);
	});
	if (!Playback->RegisterCallbacks(MoveTemp(Callbacks)))
	{
		RejectMovement(Original, TEXT("无法监听原 Montage"));
		return;
	}
	Task->ReadyForActivation();
	if (!IsActivationCurrent(Original)) { return; }
	FGGYGOMontageSectionSnapshot Snapshot;
	FQuat EntryRotation;
	if (!Playback->ReadOriginalSnapshot(Snapshot, Error) || !Playback->BeginMotion(
		Snapshot, FGGYGOActionMotionStartFacing{}, EntryRotation, Error))
	{
		RejectMovement(Original, Error);
		return;
	}
	if (!IsActivationCurrent(Original)) { return; }
	const bool bObserved = Playback->ObserveMotion(
		FGGYGOActionMotionFailureDelegate::CreateWeakLambda(this, [this, WeakPlayback, Original](int32 Id, const FString& Reason)
		{
			const auto Source = WeakPlayback.Pin();
			if (Source && Source->MotionHandle == Id) { RejectMovement(Original, Reason); }
		}),
		FGGYGOActionMotionCompletionDelegate::CreateWeakLambda(this, [this, WeakPlayback, Original](int32 Id)
		{
			const auto Source = WeakPlayback.Pin();
			if (!Source || Source->MotionHandle != Id || !IsActivationCurrent(Original)) { return; }
			Source->bMotionCompleted = true;
			CompleteMovement(Source);
		}),
		[this, &Original]() { return IsActivationCurrent(Original); }, Error);
	if (!bObserved) { RejectMovement(Original, Error); }
}

void UGGYGOGroundMovementAbility::CompleteMovement(const TSharedPtr<FGGYGOMontageActionResources>& Playback)
{
	if (!Playback->IsComplete() || Playback->MotionHandle == INDEX_NONE
		|| ActivePlayback != Playback || !IsActivationCurrent(Playback->Activation)) { return; }
	const auto Original = Playback->Activation;
	// 先归还完成的位移，再允许蓝图衔接下一次移动。
	Playback->ReleaseMotion(EGGYGOActionMotionReleaseReason::Completed);
	if (!IsActivationCurrent(Original)) { return; }
	OnGroundMovementCompleted(Playback->Movement.Get());
	RequestAbilityEnd(Original, true, false);
}

void UGGYGOGroundMovementAbility::CleanupAbilityResourcesForTermination(const FGGYGOAbilityTerminationContext& Context)
{
	if (ActivePlayback && ActivePlayback->Activation.HasSameActivation(Context.GetOriginalActivation()))
	{
		const auto Playback = MoveTemp(ActivePlayback);
		Playback->UnregisterTaskCallbacks();
		Playback->ReleaseMotion(Context.WasCancelled() ? EGGYGOActionMotionReleaseReason::Cancelled
			: EGGYGOActionMotionReleaseReason::OwnerInvalidated);
		Playback->ReleaseTask(true);
	}
	Super::CleanupAbilityResourcesForTermination(Context);
}
