/**
 * @file GGYGOSquadView.h
 * @brief 本地编队界面的槽位观察、编辑草稿和存档事务。布局、按钮流程与显示由 UMG 蓝图负责。
 */
#pragma once

#include "Blueprint/UserWidget.h"
#include "UObject/PrimaryAssetId.h"

#include "GGYGOSquadView.generated.h"

class AGGYGOCharacterBase;
class AGGYGOCharacterSlot;
class UGGYGOSquadComponent;
class UGGYGOSquadPresets;
class UGGYGOPlayerInput;
struct FOnAttributeChangeData;

/** 蓝图配置允许编入的角色。使用主资产标识，浏览不加载角色的战斗资源。 */
USTRUCT(BlueprintType)
struct FGGYGOSquadChoice
{
	GENERATED_BODY()

	UPROPERTY(EditDefaultsOnly, Category="Squad")
	FPrimaryAssetId Member;

	UPROPERTY(EditDefaultsOnly, Category="Squad")
	FText DisplayName;
};

UCLASS(Abstract, Blueprintable)
class GGYGO_API UGGYGOSquadView : public UUserWidget
{
	GENERATED_BODY()

public:
	/** 本地玩家的 PlayerState 到达或更换后重接观察。 */
	void ObserveSquad();
	bool IsEditingSquad() const { return bEditing; }

	/** 取消草稿，归还原控制器的输入模式。 */
	UFUNCTION(BlueprintCallable, Category="Squad")
	void EndDraft();

	UFUNCTION(BlueprintImplementableEvent, Category="Squad")
	void OnEditRequested();

protected:
	virtual void NativeConstruct() override;
	virtual void NativeDestruct() override;
	virtual FReply NativeOnPreviewKeyDown(const FGeometry& Geometry, const FKeyEvent& Event) override;

	UPROPERTY(EditDefaultsOnly, Category="Squad")
	TArray<FGGYGOSquadChoice> Choices;

	UFUNCTION(BlueprintImplementableEvent, Category="Squad")
	void OnSquadChanged();

	UFUNCTION(BlueprintImplementableEvent, Category="Squad")
	void OnCancelRequested();

	/** 读取实际槽实例。未装配或复制未就绪时返回 false，不伪造血量。 */
	UFUNCTION(BlueprintPure, Category="Squad")
	bool ReadSlot(int32 Index, FText& MemberName, FText& KeyLabel, float& Health, float& MaxHealth,
		float& Fraction, bool& Active) const;

	UFUNCTION(BlueprintPure, Category="Squad")
	FText GetEditorKey() const;

	/** 打开期间仅草稿可变。返回 false 表示当前输入上下文不允许接管焦点。 */
	UFUNCTION(BlueprintCallable, Category="Squad")
	bool BeginDraft();

	/** 只有原主本地玩家且权威在本机才允许提交。 */
	UFUNCTION(BlueprintPure, Category="Squad")
	bool CanEditDraft() const;

	/** 返回该位置是否被选中。 */
	UFUNCTION(BlueprintPure, Category="Squad")
	bool ReadDraft(int32 Index, FText& MemberName) const;

	/** 配置在此机器上存在时返回 true。 */
	UFUNCTION(BlueprintPure, Category="Squad")
	bool ReadChoice(int32 Index, FText& MemberName) const;

	UFUNCTION(BlueprintCallable, Category="Squad")
	void SelectSlot(int32 Index);

	UFUNCTION(BlueprintCallable, Category="Squad")
	void PlaceMember(int32 ChoiceIndex);

	UFUNCTION(BlueprintCallable, Category="Squad")
	void MoveMember(int32 Direction);

	UFUNCTION(BlueprintCallable, Category="Squad")
	void RemoveMember();

	/** 仅保存活动预设。写盘失败恢复编辑前数据，不重装当前队伍。 */
	UFUNCTION(BlueprintCallable, Category="Squad")
	bool SaveDraft();

	UFUNCTION(BlueprintCallable, Category="Squad")
	void OpenInputSettings();

private:
	void ReleaseSquad();
	void ObserveSlots();
	void HandleAttribute(const FOnAttributeChangeData& Change);

	UFUNCTION()
	void RefreshSquad();

	UFUNCTION()
	void HandleActive(AGGYGOCharacterBase* Character);

	UFUNCTION()
	void HandlePawn(APawn* Previous, APawn* Current);

	FText MemberLabel(const FPrimaryAssetId& Member) const;
	bool IsAvailable(const FPrimaryAssetId& Member) const;

	// 只跟踪这份视口订阅的真实实例，退订时不能按新的槽序反查。
	TWeakObjectPtr<UGGYGOSquadComponent> ObservedSquad;
	TArray<TWeakObjectPtr<AGGYGOCharacterSlot>> ObservedSlots;
	TWeakObjectPtr<class UEnhancedInputLocalPlayerSubsystem> InputSubsystem;

	// 打开页面时借用，关闭即释放。保存时比对原活动预设以免覆盖其它入口的修改。
	TWeakObjectPtr<UGGYGOPlayerInput> OriginalInput;
	TWeakObjectPtr<UGGYGOSquadPresets> EditingPresets;
	int32 OriginalPreset = INDEX_NONE;
	TArray<FPrimaryAssetId> OriginalMembers;
	TArray<FPrimaryAssetId> Draft;
	int32 Selected = 0;
	bool bEditing = false;
};
