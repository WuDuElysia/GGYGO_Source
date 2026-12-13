/** @file GGYGOAnimNotifyState_ActionSound.h @brief 跟随动作窗口的非循环音源。 */
#pragma once

#include "Animation/AnimNotifies/AnimNotifyState.h"

#include "GGYGOAnimNotifyState_ActionSound.generated.h"

class USoundBase;

/** 由 Montage 的排队通知驱动，结束时仅淡出同一网格上本次通知创建的音源。 */
UCLASS(meta = (DisplayName = "GGYGO Action Sound"))
class GGYGO_API UGGYGOAnimNotifyState_ActionSound : public UAnimNotifyState
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Sound")
	TObjectPtr<USoundBase> Sound;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Sound")
	FName SocketName = NAME_None;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Sound", meta = (ClampMin = "0.0"))
	float VolumeMultiplier = 1.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Sound", meta = (ClampMin = "0.01"))
	float PitchMultiplier = 1.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Sound", meta = (ClampMin = "0.0"))
	float FadeOutSeconds = 0.05f;

	virtual void NotifyBegin(USkeletalMeshComponent* MeshComp, UAnimSequenceBase* Animation,
		float TotalDuration, const FAnimNotifyEventReference& EventReference) override;
	virtual void NotifyEnd(USkeletalMeshComponent* MeshComp, UAnimSequenceBase* Animation,
		const FAnimNotifyEventReference& EventReference) override;
};
