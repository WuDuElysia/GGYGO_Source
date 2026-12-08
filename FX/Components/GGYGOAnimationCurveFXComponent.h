/** @file GGYGOAnimationCurveFXComponent.h @brief 由角色最终姿态曲线启停持续的挂载特效。 */
#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "GGYGOAnimationCurveFXComponent.generated.h"

class UNiagaraSystem;
class USkeletalMeshComponent;
class UGGYGOFXNiagaraComponent;

/** 同一曲线跨片段连续有效时复用同一实例。蓝图持有特效、挂点与局部变换配置。 */
USTRUCT(BlueprintType)
struct GGYGO_API FGGYGOAnimationCurveFX
{
	GENERATED_BODY()
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="FX")
	FName Curve;
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="FX")
	TObjectPtr<UNiagaraSystem> System = nullptr;
	/** None 绑定角色 Mesh 原点。 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="FX")
	FName Socket;
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category="FX")
	FTransform LocalTransform = FTransform::Identity;
};

/** 对角色 Mesh 已求值的曲线作边沿触发。只在图形 World 持有和释放本组件的 Niagara 实例。 */
UCLASS(ClassGroup=(FX), meta=(BlueprintSpawnableComponent))
class GGYGO_API UGGYGOAnimationCurveFXComponent : public UActorComponent
{
	GENERATED_BODY()
public:
	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category="FX")
	TArray<FGGYGOAnimationCurveFX> Effects;
protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type Reason) override;
private:
	void ReadPose();
	void Stop(int32 Index);
	TWeakObjectPtr<USkeletalMeshComponent> SourceMesh;
	FDelegateHandle PoseHandle;
	/** 已消费该次打开，即使原粒子自然完成或渲染失败，同一窗口也不会重生。 */
	TBitArray<> Open;
	UPROPERTY(Transient)
	TArray<TObjectPtr<UGGYGOFXNiagaraComponent>> Active;
};
