#include "AI/Boss/BehaviorTree/BTComposite_GGYGORepeatAction.h"
#include "AI/Boss/GGYGOBossAIController.h"
#include "AI/Boss/GGYGOBossActionSet.h"
#include "AI/Boss/GGYGOBossDefinition.h"
#include "AI/Boss/GGYGOBossState.h"
#include "BehaviorTree/BehaviorTreeComponent.h"
#include "BehaviorTree/BlackboardComponent.h"
#include "GameFramework/Pawn.h"
#include UE_INLINE_GENERATED_CPP_BY_NAME(BTComposite_GGYGORepeatAction)

namespace
{
	struct FRepeatActionMemory : FBTCompositeMemory
	{
		TWeakObjectPtr<APawn> Avatar;
		TWeakObjectPtr<AActor> Target;
		FGameplayTag Phase;
		int32 LastSearch = INDEX_NONE;
	};
}

UBTComposite_GGYGORepeatAction::UBTComposite_GGYGORepeatAction(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	NodeName = TEXT("Repeat Exclusive Action");
}

uint16 UBTComposite_GGYGORepeatAction::GetInstanceMemorySize() const { return sizeof(FRepeatActionMemory); }

void UBTComposite_GGYGORepeatAction::InitializeMemory(UBehaviorTreeComponent& OwnerComp, uint8* NodeMemory, EBTMemoryInit::Type InitType) const
{
	InitializeNodeMemory<FRepeatActionMemory>(NodeMemory, InitType);
}

void UBTComposite_GGYGORepeatAction::CleanupMemory(UBehaviorTreeComponent& OwnerComp, uint8* NodeMemory, EBTMemoryClear::Type CleanupType) const
{
	CleanupNodeMemory<FRepeatActionMemory>(NodeMemory, CleanupType);
}

int32 UBTComposite_GGYGORepeatAction::GetNextChildHandler(FBehaviorTreeSearchData& SearchData, int32 PrevChild, EBTNodeResult::Type LastResult) const
{
	auto* Memory = GetNodeMemory<FRepeatActionMemory>(SearchData);
	const auto* Controller = Cast<AGGYGOBossAIController>(SearchData.OwnerComp.GetAIOwner());
	const auto* State = Controller ? Controller->GetBossState() : nullptr;
	APawn* Avatar = Controller ? Controller->GetPawn() : nullptr;
	AActor* Target = Controller ? Controller->GetCombatTarget() : nullptr;
	if (PrevChild == BTSpecialChild::NotInitialized)
	{
		const auto* BB = SearchData.OwnerComp.GetBlackboardComponent();
		const bool bMatches = RepeatAction.IsValid() && BB && BB->GetValueAsName(TEXT("SelectedAction")) == RepeatAction.GetTagName();
		Memory->Avatar = bMatches ? Avatar : nullptr;
		Memory->Target = Target;
		Memory->Phase = State ? State->GetCurrentPhaseTag() : FGameplayTag();
		Memory->LastSearch = SearchData.SearchId;
		return 0;
	}
	if (LastResult != EBTNodeResult::Succeeded || !Avatar || Avatar != Memory->Avatar.Get() || !Target
		|| Target != Memory->Target.Get() || !State || State->GetCurrentPhaseTag() != Memory->Phase
		|| Memory->LastSearch == SearchData.SearchId)
		return BTSpecialChild::ReturnToParent;

	const auto* Definition = State->GetBossDefinition();
	const auto* Phase = Definition ? Definition->FindPhase(Memory->Phase) : nullptr;
	if (!Phase || !Phase->ActionSet || !Phase->ActionSet->IsOnlyActionInRange(RepeatAction, Avatar->GetDistanceTo(Target)))
		return BTSpecialChild::ReturnToParent;
	Memory->LastSearch = SearchData.SearchId;
	return 1;
}
