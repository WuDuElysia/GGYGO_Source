/** @file GGYGOAuthoredActionAbility.h @brief 由可视化资产配置的单动作 Montage 和事件窗口。 */
#pragma once

#include "AbilitySystem/Abilities/GGYGOGameplayAbility.h"
#include "Animation/Notifies/GGYGOAnimNotifyState_GameplayEventWindow.h"
#include "GGYGOAuthoredActionAbility.generated.h"

class UGGYGOAbilityTask_PlayMontageAndWaitForEvent;
class UAnimMontage;
class UGameplayEffect;
struct FGGYGOMontageWindowFact;

/** 每个命中窗在 Montage 上编辑独立的本地查询盒和倍率，由原激活读取。 */
UCLASS(meta=(DisplayName="动作命中"))
class GGYGO_API UGGYGOAnimNotifyState_ActionImpact : public UGGYGOAnimNotifyState_GameplayEventWindow
{
	GENERATED_BODY()
public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite) FVector Offset = FVector::ZeroVector;
	UPROPERTY(EditAnywhere, BlueprintReadWrite) FVector HalfSize = FVector::ZeroVector;
	UPROPERTY(EditAnywhere, BlueprintReadWrite) float Multiplier = 0.f;
};

/** 一次动作的原生播放资源。可选效果由 GAS 计时。 */
USTRUCT(BlueprintType)
struct FGGYGOAuthoredAction
{
	GENERATED_BODY()
	UPROPERTY(EditDefaultsOnly, BlueprintReadWrite) TObjectPtr<UAnimMontage> Montage;
	UPROPERTY(EditDefaultsOnly, BlueprintReadWrite) FVector HitOffset = FVector::ZeroVector;
	UPROPERTY(EditDefaultsOnly, BlueprintReadWrite) FVector HitHalfSize = FVector::ZeroVector;
	UPROPERTY(EditDefaultsOnly, BlueprintReadWrite) TSubclassOf<UGameplayEffect> EffectOnTarget;
	UPROPERTY(EditDefaultsOnly, BlueprintReadWrite) float AttackMultiplier = 0.f;
	UPROPERTY(EditDefaultsOnly, BlueprintReadWrite) TSubclassOf<UGameplayEffect> AddStateEffect;
	UPROPERTY(EditDefaultsOnly, BlueprintReadWrite) TSubclassOf<UGameplayEffect> RemoveStateEffect;
};

/** 同一个输入可按当前 GAS 效果选择动作。装配、窗口与命中范围均在能力蓝图中配置。 */
UCLASS(Abstract, Blueprintable)
class GGYGO_API UGGYGOAuthoredActionAbility : public UGGYGOGameplayAbility
{
	GENERATED_BODY()
protected:
	UPROPERTY(EditDefaultsOnly, Category="动作") FGGYGOAuthoredAction Action;
	UPROPERTY(EditDefaultsOnly, Category="动作") TSubclassOf<UGameplayEffect> VariantCondition;
	UPROPERTY(EditDefaultsOnly, Category="动作") FGGYGOAuthoredAction Variant;
	UPROPERTY(EditDefaultsOnly, Category="动作") TArray<FGGYGOAuthoredAction> Followups;
	UPROPERTY(EditDefaultsOnly, Category="动作") TArray<FGGYGOAuthoredAction> VariantFollowups;
	UPROPERTY(EditDefaultsOnly, Category="动作") FGameplayTag FinishWindow;
	UPROPERTY(EditDefaultsOnly, Category="动作") FGameplayTag ImpactWindow;
	UPROPERTY(EditDefaultsOnly, Category="动作") FGameplayTag StateChangeWindow;
	UPROPERTY(EditDefaultsOnly, Category="动作") TSubclassOf<AActor> TargetClass;

	void ActivateAbilityBody(const FGGYGOAbilityActivationHandle& Original, FGameplayAbilitySpecHandle Handle,
		const FGameplayAbilityActorInfo* ActorInfo, FGameplayAbilityActivationInfo ActivationInfo,
		const FGameplayEventData* TriggerEventData) override;

	void InputPressed(FGameplayAbilitySpecHandle Handle, const FGameplayAbilityActorInfo* ActorInfo,
		FGameplayAbilityActivationInfo Info) override;
	void CleanupAbilityResourcesForTermination(const FGGYGOAbilityTerminationContext& Context) override;

private:
	// 激活时选定形态；一次额外按下只消费当前动作的连段窗。
	TWeakObjectPtr<UGGYGOAbilityTask_PlayMontageAndWaitForEvent> StageTask;
	bool bVariantChain = false;
	bool bCanChain = false;
	bool bBufferOpen = false;
	bool bPressedInBuffer = false;
	int32 NextIndex = 0;
	void AdvanceStage(const FGGYGOAbilityActivationHandle& Original);
	void PlayStage(const FGGYGOAbilityActivationHandle& Original, const FGGYGOAuthoredAction& Selection, bool bFirstStage);
	void ReceiveWindow(const FGGYGOAbilityActivationHandle& Original, const FGGYGOAuthoredAction& Selection,
		const FGGYGOMontageWindowFact& Fact);
};
