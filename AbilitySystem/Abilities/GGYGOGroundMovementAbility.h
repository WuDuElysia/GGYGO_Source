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
};
