/** @file GGYGOAnimNotifyState_ActionSound.cpp @brief 动作音源依附网格，随各自的原窗口收尾。 */
#include "Animation/Notifies/GGYGOAnimNotifyState_ActionSound.h"

#include "Animation/AnimNotifyQueue.h"
#include "Animation/AnimSequenceBase.h"
#include "Components/AudioComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "Sound/SoundBase.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(GGYGOAnimNotifyState_ActionSound)

namespace
{
	FName ActionSoundTag(const FAnimNotifyEventReference& Event)
	{
		// 引擎向本次排队 Begin 和 End 交付同一个编号。共享的通知资产自身不存运行状态。
		return FName(TEXT("GGYGOActionSound"), Event.GetNotifyInstanceID());
	}
}

void UGGYGOAnimNotifyState_ActionSound::NotifyBegin(USkeletalMeshComponent* MeshComp, UAnimSequenceBase* Animation,
	float TotalDuration, const FAnimNotifyEventReference& EventReference)
{
	if (!IsValid(MeshComp) || !MeshComp->GetWorld() || MeshComp->GetWorld()->IsNetMode(NM_DedicatedServer)) { return; }
	if (!IsValid(Sound) || Sound->IsLooping() || (!SocketName.IsNone() && !MeshComp->DoesSocketExist(SocketName))
		|| !FMath::IsFinite(VolumeMultiplier) || VolumeMultiplier <= 0.f || !FMath::IsFinite(PitchMultiplier)
		|| PitchMultiplier <= 0.f || !FMath::IsFinite(FadeOutSeconds) || FadeOutSeconds < 0.f
		|| EventReference.GetNotifyInstanceID() == INDEX_NONE)
	{
		UE_LOG(LogTemp, Error, TEXT("动作声 [%s] 音源、挂点、播放参数或排队通知实例无效。"), *GetPathNameSafe(Animation));
		return;
	}
	if (UAudioComponent* Audio = UGameplayStatics::SpawnSoundAttached(Sound, MeshComp, SocketName,
		FVector::ZeroVector, FRotator::ZeroRotator, EAttachLocation::KeepRelativeOffset, true, VolumeMultiplier, PitchMultiplier))
	{
		Audio->ComponentTags.Add(ActionSoundTag(EventReference));
	}
}

void UGGYGOAnimNotifyState_ActionSound::NotifyEnd(USkeletalMeshComponent* MeshComp, UAnimSequenceBase* Animation,
	const FAnimNotifyEventReference& EventReference)
{
	if (!IsValid(MeshComp) || EventReference.GetNotifyInstanceID() == INDEX_NONE) { return; }
	const FName Tag = ActionSoundTag(EventReference);
	for (USceneComponent* Child : MeshComp->GetAttachChildren())
	{
		auto* Audio = Cast<UAudioComponent>(Child);
		if (IsValid(Audio) && Audio->ComponentTags.RemoveSingle(Tag))
		{
			Audio->FadeOut(FadeOutSeconds, 0.f);
			return;
		}
	}
}
