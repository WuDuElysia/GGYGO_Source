/** @file GGYGOGroundMovementAbility.h @brief 由能力蓝图配置的地面 Montage 与原曲线位移。 */
#pragma once

#include "AbilitySystem/Abilities/GGYGOGameplayAbility.h"
#include "GGYGOGroundMovementAbility.generated.h"

class UAnimMontage;
class UGGYGOCharacterMovementComponent;
struct FGGYGOMontageActionResources;

/** 播放和位移都自然完成时，将原 CMC 交给能力蓝图处理衔接。 */
UCLASS(Abstract, Blueprintable)
class GGYGO_API UGGYGOGroundMovementAbility : public UGGYGOGameplayAbility
{
	GENERATED_BODY()

protected:
	UPROPERTY(EditDefaultsOnly, Category = "动作")
	TObjectPtr<UAnimMontage> MovementMontage;

	UPROPERTY(EditDefaultsOnly, Category = "动作")
	FName MotionSlot;

	UPROPERTY(EditDefaultsOnly, Category = "动作")
	FName MotionSection;

	/** 可选的原 Montage 单点。留空时只走整段自然完成。 */
	UPROPERTY(EditDefaultsOnly, Category = "动作")
	FName TransitionNotifyName;

	/** 到达作者点时调用一次。蓝图接受时提交下一步移动意图，原动作当场交回。 */
	UFUNCTION(BlueprintImplementableEvent, Category = "动作")
	bool TryTakeGroundMovementTransition(UGGYGOCharacterMovementComponent* Movement);

	UFUNCTION(BlueprintImplementableEvent, Category = "动作")
	void OnGroundMovementCompleted(UGGYGOCharacterMovementComponent* Movement);

	bool CanActivateAbilityAdditional(FGameplayAbilitySpecHandle Handle, const FGameplayAbilityActorInfo* ActorInfo,
		const FGameplayTagContainer* SourceTags, const FGameplayTagContainer* TargetTags,
		FGameplayTagContainer* OptionalRelevantTags) const override;
	void ActivateAbilityBody(const FGGYGOAbilityActivationHandle& Original, FGameplayAbilitySpecHandle Handle,
		const FGameplayAbilityActorInfo* ActorInfo, FGameplayAbilityActivationInfo ActivationInfo,
		const FGameplayEventData* TriggerEventData) override;
	void CleanupAbilityResourcesForTermination(const FGGYGOAbilityTerminationContext& Context) override;

private:
	void CompleteMovement(const TSharedPtr<FGGYGOMontageActionResources>& Playback);
	void RejectMovement(const FGGYGOAbilityActivationHandle& Original, const FString& Reason);
	TSharedPtr<FGGYGOMontageActionResources> ActivePlayback;
	bool bTransitionPointConsumed = false;
};
