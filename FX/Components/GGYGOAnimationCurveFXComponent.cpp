/** @file GGYGOAnimationCurveFXComponent.cpp @brief 消费已求值的动画窗口，不推进动画时间。 */
#include "FX/Components/GGYGOAnimationCurveFXComponent.h"
#include "Animation/AnimInstance.h"
#include "Components/SkeletalMeshComponent.h"
#include "FX/Components/GGYGOFXNiagaraComponent.h"
#include "GameFramework/Character.h"
#include "NiagaraSystem.h"

DEFINE_LOG_CATEGORY_STATIC(LogGGYGOAnimationCurveFX, Log, All);

void UGGYGOAnimationCurveFXComponent::BeginPlay()
{
	Super::BeginPlay();
	if (GetNetMode() == NM_DedicatedServer || Effects.IsEmpty()) { return; }
	const ACharacter* Character = Cast<ACharacter>(GetOwner());
	USkeletalMeshComponent* Mesh = Character ? Character->GetMesh() : nullptr;
	if (!IsValid(Mesh))
	{
		UE_LOG(LogGGYGOAnimationCurveFX, Error, TEXT("%s 缺角色 Mesh。"), *GetPathName());
		return;
	}
	for (const FGGYGOAnimationCurveFX& Cue : Effects)
	{
		if (Cue.Curve.IsNone() || !IsValid(Cue.System) || !Cue.LocalTransform.IsValid()
			|| (!Cue.Socket.IsNone() && !Mesh->DoesSocketExist(Cue.Socket)))
		{
			UE_LOG(LogGGYGOAnimationCurveFX, Error, TEXT("%s 的曲线、系统、变换或挂点无效：%s / %s / %s"),
				*GetPathName(), *Cue.Curve.ToString(), *GetNameSafe(Cue.System), *Cue.Socket.ToString());
			return;
		}
	}
	SourceMesh = Mesh;
	Open.Init(false, Effects.Num());
	Active.SetNum(Effects.Num());
	PoseHandle = Mesh->RegisterOnBoneTransformsFinalizedDelegate(
		FOnBoneTransformsFinalizedMultiCast::FDelegate::CreateUObject(this, &ThisClass::ReadPose));
	ReadPose();
}

void UGGYGOAnimationCurveFXComponent::ReadPose()
{
	USkeletalMeshComponent* Mesh = SourceMesh.Get();
	const UAnimInstance* Anim = Mesh ? Mesh->GetAnimInstance() : nullptr;
	for (int32 Index = 0; Index < Active.Num(); ++Index)
	{
		const FGGYGOAnimationCurveFX& Cue = Effects[Index];
		const bool bOpen = Anim && Anim->GetCurveValue(Cue.Curve) > KINDA_SMALL_NUMBER;
		if (bOpen == Open[Index]) { continue; }
		Open[Index] = bOpen;
		if (!bOpen)
		{
			Stop(Index);
			continue;
		}
		UGGYGOFXNiagaraComponent* FX = NewObject<UGGYGOFXNiagaraComponent>(GetOwner());
		Active[Index] = FX;
		FX->SetupAttachment(Mesh, Cue.Socket);
		FX->SetRelativeTransform(Cue.LocalTransform);
		FX->SetAsset(Cue.System);
		FString Error;
		if (!FX->ConfigureField(FGGYGOFXFieldSettings{}, Error) || !FX->ConfigureSceneLightingSource(GetOwner(), Error))
		{
			UE_LOG(LogGGYGOAnimationCurveFX, Error, TEXT("%s %s：%s"), *GetPathName(), *Cue.Curve.ToString(), *Error);
			Stop(Index);
			continue;
		}
		FX->RegisterComponent();
		FX->Activate(true);
	}
}

void UGGYGOAnimationCurveFXComponent::Stop(int32 Index)
{
	UGGYGOFXNiagaraComponent* FX = Active[Index];
	Active[Index] = nullptr;
	if (IsValid(FX)) { FX->DestroyComponent(); }
}

void UGGYGOAnimationCurveFXComponent::EndPlay(const EEndPlayReason::Type Reason)
{
	if (SourceMesh.IsValid()) { SourceMesh->UnregisterOnBoneTransformsFinalizedDelegate(PoseHandle); }
	SourceMesh.Reset();
	for (int32 Index = 0; Index < Active.Num(); ++Index) { Stop(Index); }
	Active.Reset();
	Open.Empty();
	Super::EndPlay(Reason);
}
