! RUN: %flang %s -O3 -ffast-math -fveclib=ArmPL --target=aarch64 -mcpu=neoverse-v1 -S -o - | FileCheck %s
! REQUIRES: aarch64-registered-target

! CHECK-LABEL: frem_kernel_
! CHECK: bl armpl_svfmod_f64_x

  subroutine frem_kernel(a, b, c, n)
    integer, intent(in) :: n
    real(8), intent(in)  :: a(n), b(n)
    real(8), intent(out) :: c(n)
    integer :: i

    do i = 1, n
       c(i) = modulo(a(i), b(i))
    end do
  end subroutine frem_kernel