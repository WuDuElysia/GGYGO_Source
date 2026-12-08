#pragma once

#include "BehaviorTree/BTCompositeNode.h"
#include "GameplayTagContainer.h"
#include "BTComposite_GGYGORepeatAction.generated.h"

/** 首个子节点执行已选能力。原能力成功后，只有该动作独占当前距离时才进入第二个（重选、执行）分支。 */
UCLASS(meta=(DisplayName="GGYGO Repeat Exclusive Action"))
class GGYGO_API UBTComposite_GGYGORepeatAction : public UBTCompositeNode
{
	GENERATED_BODY()
public:
	UBTComposite_GGYGORepeatAction(const FObjectInitializer& ObjectInitializer);
	UPROPERTY(EditAnywhere, Category="Action", meta=(Categories="BossAction"))
	FGameplayTag RepeatAction;

	virtual uint16 GetInstanceMemorySize() const override;
	virtual void InitializeMemory(UBehaviorTreeComponent& OwnerComp, uint8* NodeMemory, EBTMemoryInit::Type InitType) const override;
	virtual void CleanupMemory(UBehaviorTreeComponent& OwnerComp, uint8* NodeMemory, EBTMemoryClear::Type CleanupType) const override;
protected:
	virtual int32 GetNextChildHandler(FBehaviorTreeSearchData& SearchData, int32 PrevChild, EBTNodeResult::Type LastResult) const override;
};
